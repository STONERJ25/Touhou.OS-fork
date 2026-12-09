/* linux, native, linuxroot: running programs built for Linux (docs/COMPAT.md) and installing the Linux distribution they use (docs/UNIFIED_ROOT.md, phase 1B).
 *
 * The kernel answers a Linux program's system calls with the Linux personality. Since 2026-11-17 execve picks the personality from the file by itself (a PT_INTERP, the
 * GNU/Linux OS/ABI byte or a GNU ABI note say Linux; the "Gensokyo" note every program of this build carries says native), so a Linux program starts from the shell by its
 * name and a native tool from a Linux shell by its path; `linux` and `native` stay as the explicit override for one exec: for a program that carries no marker (the
 * freestanding ones of /ScarletDevilMansion/share/linux-tests) and for a path that has to be read in the other world.
 *
 * Since phase 1B there is one tree: `linuxroot FILE.tar` unpacks a distribution into / itself, next to TouhouOS's own files (which phase 1A moved into the thematic
 * directories), and a Linux program runs in the real root like any other, so `python3` typed in the native shell is /usr/bin/python3 and a file a Linux program writes in
 * ~ is the file `cat` reads there. Only a read-only ext4 volume mounted on /linux by hand (docs/EXT4.md) is still a root of its own, as before; phase 4 replaces it. */
#include "kappabox.h"
#include <limits.h>
#include <stdarg.h>
#include <gensokyo.h>
#include <sys/statfs.h>
#include <utime.h>
#include <etcstore.h>
#include <z.h>

#define LINUX_ROOT "/linux"

/* linux [-r] PROGRAM [ARGUMENT...]   (PROGRAM is a path: no search through the path variable, as with a program started by ./)
 * The distribution is in the real root, so every path is a real one ("linux /bin/ls" is the distribution's /usr/bin/ls). Only while a volume is mounted on /linux (a read-only
 * ext4 Linux disk) is the path read in that tree, and -r runs the program in the real root instead. */
APPLET(linux) {
    int first = 1, real_root = 0;
    if (argc > 1 && !strcmp(argv[1], "-r")) { real_root = 1; first = 2; }
    if (argc <= first) { kb_error("usage: linux [-r] PROGRAM [ARGUMENT...]"); return 2; }
    if (gap_setabi(ABI_LINUX | (real_root ? ABI_NOROOT : 0)) < 0) { kb_error("cannot select the Linux personality: %s", strerror(errno)); return 1; }
    execv(argv[first], &argv[first]);
    kb_error("cannot run '%s': %s", argv[first], strerror(errno));
    return errno == ENOENT ? 127 : 126;
}

/* native PROGRAM [ARGUMENT...]: the other way round: PROGRAM is a native program, looked up in the real root (not in a Linux volume on /linux) whoever runs this. */
APPLET(native) {
    if (argc < 2) { kb_error("usage: native PROGRAM [ARGUMENT...]"); return 2; }
    if (gap_setabi(ABI_NATIVE) < 0) { kb_error("cannot select the native personality: %s", strerror(errno)); return 1; }
    execvp(argv[1], &argv[1]);
    kb_error("cannot run '%s': %s", argv[1], strerror(errno));
    return errno == ENOENT ? 127 : 126;
}

/* Is something mounted on /linux? A mounted filesystem has a device number of its own. */
static int root_mounted(void) {
    struct stat a, b;
    if (stat(LINUX_ROOT, &a) < 0 || stat("/", &b) < 0) return 0;
    return a.st_dev != b.st_dev;
}

/* =====================================================================================================================================================================
 * linuxroot: a Linux distribution in the system's own root (docs/UNIFIED_ROOT.md, phase 1B)
 *
 *   linuxroot FILE.tar[.gz]   unpacks the distribution into /. What goes where is the plan's rules, decided member by member:
 *                               written:  below usr/ var/ opt/ srv/ (directories, never links), etc/ but for the files TouhouOS shares with it (rule 4: passwd
 *                                         group shadow gshadow hostname hosts resolv.conf motd os-release) and every etc/NAME.new (where etcstore writes the next
 *                                         version of a file), and a link NAME -> usr/NAME at the top for a name the plan does not keep (lib32 -> usr/lib32)
 *                               the system's own: bin, sbin, lib, lib64 must be links to usr/bin, usr/sbin, usr/lib, usr/lib64 (merged /usr, as the system has them):
 *                                         an archive laid out otherwise is refused before anything is written, and so is one without a bin link
 *                               never written: everything else (home root tmp proc sys dev run boot mnt media linux, the thematic directories, files at the top,
 *                                         any other link at the top: media -> usr/share/media, opt -> /ScarletDevilMansion)
 *                             An archive that is not whole (no end-of-archive block, a .tar.gz without its gzip trailer) is refused before anything is written. A
 *                             member whose name the system cannot take (255 bytes a name, 1023 a path) is skipped with a line, like an unsafe one. A file that is
 *                             already there is kept, except TouhouOS's two fallbacks /usr/bin/sh and /usr/bin/env (rule 3), which the distribution's own files
 *                             replace. A set-user-ID or set-group-ID bit stays when the file keeps the archive's owner or group (root, or a merged system account:
 *                             final_mode), so that the distribution's su, sudo and passwd work; a bit on a file whose owner had to be replaced is dropped. The
 *                             distribution's system accounts are merged into passwd, group and shadow where both the name and the id are free (and never with
 *                             gid 0), in RAM only (etcstore.h), and its login.defs and PAM are told to write SHA-512 crypt hashes (use_sha512). Everything written
 *                             is listed, as it is written, in the manifest.
 *   linuxroot -d              removes exactly what the manifest lists: the files and links, the accounts, then the directories it made, deepest first, never one that
 *                             holds something else, and never through a link: a directory on the way that has become a link leaves what lies below it alone.
 *                             Then it puts the two fallbacks back. A program of the distribution that still runs is not stopped: like a package removal on Linux,
 *                             its files go and it keeps what it has open and mapped (tmpfs frees the pages when it ends); what it starts afterwards from the
 *                             distribution is not found any more.
 *   linuxroot                 says whether a distribution is installed (from the manifest), or a Linux volume is mounted on /linux.
 *
 * The manifest (/var/lib/touhouos/linuxroot.manifest, text, one entry per line, the path last so that it may hold spaces; a name with a newline is never unpacked):
 *     # linuxroot manifest 1          the first line
 *     archive PATH / time SECONDS     where it came from and when
 *     dir PATH                        a directory that linuxroot made (the system's own /usr, /etc, /var ... are never listed)
 *     file PATH / link PATH           a file (a hard link is a file too) or a symbolic link it wrote
 *     fallback PATH                   one of TouhouOS's fallbacks that the distribution's file replaced
 *     group NAME GID / user NAME UID  an account it added (a user's shadow line, locked, comes and goes with it)
 *     done FILES LINKS DIRS USERS GROUPS    the last line, once everything was written
 * ===================================================================================================================================================================== */

#define MANIFEST       ETC_LINUXROOT_MANIFEST
#define MANIFEST_HEAD  "# linuxroot manifest 1"
#define BLOCK          512
#define IOBUF          65536
#define META_MAX       (1 << 20)

/* Rule 3 of the plan: TouhouOS is complete without a distribution, and these two links are what scripts need; kernel/fs/layout.c makes them at every start. */
static const char *const FALLBACK[][2] = { { "/usr/bin/sh", "/ScarletDevilMansion/bin/gapsh" }, { "/usr/bin/env", "/ScarletDevilMansion/bin/env" } };

/* ---------------------------------------------------------------------------------------------------------------------------------------- reading the archive
 * A tar reader of its own (POSIX ustar, GNU long names and links, base-256 numbers, pax extended headers; gzip through libz), because linuxroot decides member by member
 * what is written where, which the tar applet cannot be asked to do. */

typedef struct {
    int fd, gz, eof, err;
    int in_stream;                  /* gzip: inside a member whose end (Z_STREAM_END, the trailer checked) has not come yet */
    int stop_at_end;                /* gzip: arc_read returns at the end of a member instead of going on into the next one */
    ZStream z;
    uint8_t *ibuf;
    size_t ipos, ilen;
} Arc;

typedef struct {
    char name[4096], link[4096];
    unsigned mode;
    uint64_t size;
    int64_t mtime;
    uint32_t uid, gid;
    char type;
    bool toolong;                   /* a GNU long name or link, or a pax path or linkpath, longer than the 4095 bytes kept of it */
} Member;

static int arc_refill(Arc *a) {
    if (a->eof) return 0;
    ssize_t n;
    do n = read(a->fd, a->ibuf, IOBUF); while (n < 0 && errno == EINTR);
    if (n < 0) { a->err = errno; return -1; }
    a->ipos = 0;
    a->ilen = (size_t)n;
    if (n == 0) a->eof = 1;
    return (int)n;
}

static int arc_open(Arc *a, const char *path) {
    memset(a, 0, sizeof *a);
    a->fd = open(path, O_RDONLY);
    if (a->fd < 0) return -1;
    a->ibuf = malloc(IOBUF);
    if (!a->ibuf || arc_refill(a) < 0) { int e = a->ibuf ? a->err : ENOMEM; free(a->ibuf); close(a->fd); errno = e; return -1; }
    a->gz = a->ilen >= 2 && a->ibuf[0] == 0x1F && a->ibuf[1] == 0x8B;
    if (a->gz && z_inflate_init(&a->z, Z_GZIP)) { free(a->ibuf); close(a->fd); errno = ENOMEM; return -1; }
    a->in_stream = a->gz;
    return 0;
}

static void arc_close(Arc *a) {
    if (a->gz) z_inflate_end(&a->z);
    free(a->ibuf);
    if (a->fd >= 0) close(a->fd);
    a->fd = -1;
}

/* Up to n bytes of the uncompressed archive; fewer only at its end. -1 on a read error or damaged compressed data. */
static ssize_t arc_read(Arc *a, void *buf, size_t n) {
    uint8_t *out = buf;
    size_t got = 0;
    if (!a->gz) {
        while (got < n) {
            if (a->ipos == a->ilen && arc_refill(a) <= 0) break;
            size_t take = a->ilen - a->ipos < n - got ? a->ilen - a->ipos : n - got;
            memcpy(out + got, a->ibuf + a->ipos, take);
            a->ipos += take;
            got += take;
        }
        return a->err ? -1 : (ssize_t)got;
    }
    while (got < n) {
        if (a->z.avail_in == 0) {
            if (a->ipos == a->ilen && arc_refill(a) <= 0) break;
            a->z.next_in = a->ibuf + a->ipos;
            a->z.avail_in = a->ilen - a->ipos;
            a->ipos = a->ilen;
        }
        if (!a->in_stream) {                                            /* the next gzip member (concatenated .gz files make one stream) */
            if (a->stop_at_end) break;
            a->in_stream = 1;
        }
        a->z.next_out = out + got;
        a->z.avail_out = n - got;
        int rc = z_inflate(&a->z);
        got = n - a->z.avail_out;
        if (rc == Z_STREAM_END) {                                       /* a member ended, its trailer checked */
            z_inflate_reset(&a->z);
            a->in_stream = 0;
            continue;
        }
        if (rc < 0 && rc != Z_BUF_ERROR) { a->err = EIO; return -1; }
    }
    return a->err ? -1 : (ssize_t)got;
}

/* After the end-of-archive block: is the archive complete? A .tar.gz must also reach the end of its gzip member (the trailer that
 * holds its length and checksum): an archive cut short is refused, even when the cut falls between two of its members
 * (docs/reviews/2026-12-01-unify.md, F9). What follows the end-of-archive block inside the member (the second zero block, the
 * padding of a record) is read and dropped. 0, or -1 with *why. */
static int arc_finish(Arc *a, const char **why) {
    if (!a->gz) return 0;
    static uint8_t scratch[IOBUF];
    a->stop_at_end = 1;
    while (a->in_stream) {
        ssize_t r = arc_read(a, scratch, sizeof scratch);
        if (r < 0) { *why = "the compressed data is damaged"; return -1; }
        if (r == 0 && a->in_stream) { *why = "the compressed archive was cut short (its gzip trailer is missing)"; return -1; }
    }
    return 0;
}

static uint64_t parse_num(const uint8_t *p, size_t n) {
    if (p[0] & 0x80) {                                                  /* GNU base-256 */
        uint64_t v = p[0] & 0x3F;
        for (size_t i = 1; i < n; i++) v = (v << 8) | p[i];
        return v;
    }
    uint64_t v = 0;
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = (v << 3) | (uint64_t)(p[i] - '0');
    return v;
}

static void field(char *dst, size_t dn, const uint8_t *p, size_t n) {
    size_t l = 0;
    while (l < n && p[l]) l++;
    if (l >= dn) l = dn - 1;
    memcpy(dst, p, l);
    dst[l] = 0;
}

/* pax records, "LEN key=value\n": the keys that change what is unpacked (*have: 1 path, 2 linkpath, 4 size, 8 mtime, 16 uid, 32 gid,
 * 64 a path or linkpath longer than the 4095 bytes kept) */
static void parse_pax(const uint8_t *d, size_t n, Member *m, int *have) {
    for (size_t i = 0; i < n;) {
        size_t len = 0, j = i;
        while (j < n && d[j] >= '0' && d[j] <= '9') len = len * 10 + (size_t)(d[j++] - '0');
        if (j >= n || d[j] != ' ' || len == 0 || i + len > n || len < (j - i) + 2) break;
        const char *rec = (const char *)d + j + 1;
        size_t rl = len - (j - i) - 1;
        if (rl && rec[rl - 1] == '\n') rl--;
        const char *eq = memchr(rec, '=', rl);
        if (eq) {
            size_t kl = (size_t)(eq - rec), vl = rl - kl - 1;
            char val[4096];
            if (vl >= sizeof val) {
                vl = sizeof val - 1;
                if ((kl == 4 && !memcmp(rec, "path", 4)) || (kl == 8 && !memcmp(rec, "linkpath", 8))) *have |= 64;
            }
            memcpy(val, eq + 1, vl);
            val[vl] = 0;
            if (kl == 4 && !memcmp(rec, "path", 4)) { strlcpy(m->name, val, sizeof m->name); *have |= 1; }
            else if (kl == 8 && !memcmp(rec, "linkpath", 8)) { strlcpy(m->link, val, sizeof m->link); *have |= 2; }
            else if (kl == 4 && !memcmp(rec, "size", 4)) { m->size = strtoull(val, NULL, 10); *have |= 4; }
            else if (kl == 5 && !memcmp(rec, "mtime", 5)) { m->mtime = (int64_t)strtoll(val, NULL, 10); *have |= 8; }
            else if (kl == 3 && !memcmp(rec, "uid", 3)) { m->uid = (uint32_t)strtoul(val, NULL, 10); *have |= 16; }
            else if (kl == 3 && !memcmp(rec, "gid", 3)) { m->gid = (uint32_t)strtoul(val, NULL, 10); *have |= 32; }
        }
        i += len;
    }
}

/* The next member, with its long name or pax header applied. 1, 0 at the end-of-archive block, -1 when the archive is damaged or ends
 * without that block (cut short between two members: docs/reviews/2026-12-01-unify.md, F9) (*why says how). */
static int next_member(Arc *a, Member *m, const char **why) {
    uint8_t h[BLOCK];
    static Member px;
    int have_px = 0, have_long = 0, have_longlink = 0;
    bool toolong = false;
    static char long_name[4096], long_link[4096];
    for (;;) {
        ssize_t n = arc_read(a, h, BLOCK);
        if (n < 0) { *why = a->gz ? "the compressed data is damaged" : strerror(a->err); return -1; }
        if (n == 0) { *why = "the archive ends without its end-of-archive block: it was cut short"; return -1; }
        if (n < BLOCK) { *why = "the archive ends in the middle of a header"; return -1; }
        int zero = 1;
        for (int i = 0; i < BLOCK && zero; i++) zero = h[i] == 0;
        if (zero) return 0;
        unsigned sum = 0;
        for (int i = 0; i < BLOCK; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
        if (sum != parse_num(h + 148, 8)) { *why = "a header is damaged (its checksum does not match): this is not a tar archive"; return -1; }
        char type = (char)h[156];
        uint64_t size = parse_num(h + 124, 12);
        if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
            if (size > META_MAX) { *why = "an extended header is too large"; return -1; }
            size_t padded = (size_t)((size + BLOCK - 1) & ~(uint64_t)(BLOCK - 1));
            uint8_t *d = malloc(padded ? padded : 1);
            if (!d) { *why = "out of memory"; return -1; }
            if (arc_read(a, d, padded) != (ssize_t)padded) { free(d); *why = "the archive ends in the middle of an extended header"; return -1; }
            if (type == 'L' || type == 'K') {
                char *dst = type == 'L' ? long_name : long_link;
                size_t l = size < 4095 ? (size_t)size : 4095;
                memcpy(dst, d, l);
                dst[l] = 0;
                if (size > 4095 && memchr(d + 4095, 0, (size_t)size - 4095) != d + 4095) toolong = true;     /* more than 4095 bytes before its NUL */
                if (type == 'L') have_long = 1; else have_longlink = 1;
            } else if (type == 'x') {
                memset(&px, 0, sizeof px);
                parse_pax(d, (size_t)size, &px, &have_px);
            }
            free(d);                                                    /* 'g' (global pax defaults) is read and ignored */
            continue;
        }
        memset(m, 0, sizeof *m);
        m->type = type ? type : '0';
        m->mode = (unsigned)parse_num(h + 100, 8) & 07777;
        m->uid = (uint32_t)parse_num(h + 108, 8);
        m->gid = (uint32_t)parse_num(h + 116, 8);
        m->size = size;
        m->mtime = (int64_t)parse_num(h + 136, 12);
        field(m->link, sizeof m->link, h + 157, 100);
        char nm[101], prefix[156] = "";
        field(nm, sizeof nm, h, 100);
        if (!memcmp(h + 257, "ustar", 5) && h[262] != ' ') field(prefix, sizeof prefix, h + 345, 155);
        if (prefix[0]) snprintf(m->name, sizeof m->name, "%s/%s", prefix, nm);
        else strlcpy(m->name, nm, sizeof m->name);
        if (have_long) strlcpy(m->name, long_name, sizeof m->name);
        if (have_longlink) strlcpy(m->link, long_link, sizeof m->link);
        if (have_px & 1) strlcpy(m->name, px.name, sizeof m->name);
        if (have_px & 2) strlcpy(m->link, px.link, sizeof m->link);
        if (have_px & 4) m->size = px.size;
        if (have_px & 8) m->mtime = px.mtime;
        if (have_px & 16) m->uid = px.uid;
        if (have_px & 32) m->gid = px.gid;
        m->toolong = toolong || (have_px & 64);
        return 1;                                                       /* whatever the type, `size` bytes of data follow (as the tar applet reads it) */
    }
}

/* Reads (fd >= 0: writes into fd) or skips the data of a member. 0, -1 on a damaged archive, -2 on a write error (errno). */
static int member_data(Arc *a, const Member *m, int fd, char *keep, size_t keepcap) {
    static uint8_t buf[IOBUF];
    uint64_t left = m->size, padded = (m->size + BLOCK - 1) & ~(uint64_t)(BLOCK - 1);
    size_t kept = 0;
    while (padded) {
        size_t want = padded < IOBUF ? (size_t)padded : IOBUF;
        if (arc_read(a, buf, want) != (ssize_t)want) return -1;
        size_t useful = left < want ? (size_t)left : want;
        if (fd >= 0) {
            for (size_t done = 0; done < useful;) {
                ssize_t w = write(fd, buf + done, useful - done);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) return -2;
                done += (size_t)w;
            }
        }
        if (keep && kept < keepcap) {
            size_t take = useful < keepcap - kept ? useful : keepcap - kept;
            memcpy(keep + kept, buf, take);
            kept += take;
        }
        left -= useful;
        padded -= want;
    }
    if (keep) keep[kept < keepcap ? kept : keepcap - 1] = 0;
    return 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------- the rules of the plan */

static const char *const SHARED_ETC[] = { "passwd", "group", "shadow", "gshadow", "hostname", "hosts", "resolv.conf", "motd", "os-release", NULL };
static const char *const WRITTEN[] = { "usr", "var", "opt", "srv", "etc", NULL };
static const char *const MERGED[] = { "bin", "sbin", "lib", "lib64", NULL };
/* never written at the top, not even as a link into usr/ (the plan's list; the thematic directories and anything else the system has
 * there are kept because they exist) */
static const char *const NEVER_TOP[] = { "home", "root", "tmp", "proc", "sys", "dev", "run", "boot", "mnt", "media", "linux", NULL };

static bool one_of(const char *s, size_t n, const char *const *list) {
    for (int i = 0; list[i]; i++) if (strlen(list[i]) == n && !memcmp(list[i], s, n)) return true;
    return false;
}

/* A member's name as a path below "/": leading "/" and "./" dropped, "//" and "/./" folded, a trailing "/" dropped; "" is the top itself (the "./" entry of an
 * archive made with `tar -C DIR .`). -1 for a ".." component, a newline (which the manifest could not hold) or a name that is too long. */
static int clean_name(const char *in, char *out, size_t n) {
    size_t o = 0;
    for (const char *p = in; *p;) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (!(l == 1 && p[0] == '.')) {
            if (l == 2 && p[0] == '.' && p[1] == '.') return -1;
            if (memchr(p, '\n', l) || o + l + 2 > n) return -1;
            if (o) out[o++] = '/';
            memcpy(out + o, p, l);
            o += l;
        }
        p += l;
    }
    out[o] = 0;
    return 0;
}

enum { C_WRITE, C_SHARED, C_SYSLINK, C_OUTSIDE, C_UNMERGED };

/* Is LINK the text "usr/NAME" (or "/usr/NAME", trailing slashes allowed) for the top-level NAME (TL bytes)? */
static bool into_usr(const char *name, size_t tl, const char *link) {
    const char *t = link;
    if (*t == '/') t++;
    size_t ll = strlen(t);
    while (ll && t[ll - 1] == '/') ll--;
    return ll == 4 + tl && !memcmp(t, "usr/", 4) && !memcmp(t + 4, name, tl);
}

/* What the plan says about the member PATH (cleaned, no leading "/") of type TYPE ('2' a symbolic link to LINK). */
static int classify(const char *path, char type, const char *link) {
    const char *slash = strchr(path, '/');
    size_t tl = slash ? (size_t)(slash - path) : strlen(path);
    if (one_of(path, tl, MERGED)) return !slash && type == '2' && into_usr(path, tl, link) ? C_SYSLINK : C_UNMERGED;
    if (one_of(path, tl, WRITTEN)) {
        if (!slash) return type == '5' ? C_WRITE : C_OUTSIDE;           /* usr var opt srv etc are directories: never a link (opt -> /ScarletDevilMansion) */
        if (tl == 3 && !memcmp(path, "etc", 3)) {                      /* the shared files, and every etc/NAME.new (etcstore writes NAME.new beside NAME: */
            const char *e = strchr(slash + 1, '/');                     /* F1 of the review), and whatever lies below such a name: etc/shadow.new/x would */
            size_t nl = e ? (size_t)(e - slash - 1) : strlen(slash + 1);        /* make /etc/shadow.new a directory */
            if (one_of(slash + 1, nl, SHARED_ETC) || (nl > 4 && !memcmp(slash + 1 + nl - 4, ".new", 4))) return C_SHARED;
        }
        return C_WRITE;
    }
    if (!slash && type == '2' && into_usr(path, tl, link) && !one_of(path, tl, NEVER_TOP)) return C_WRITE;      /* lib32 -> usr/lib32, libx32 -> usr/libx32 */
    return C_OUTSIDE;
}

/* The root on disk (docs/UNIFIED_ROOT.md, phase 4). When the kernel found the OUTSIDEWORLD volume, it is mounted on /.boundary/OutsideWorld and its usr, var,
 * opt, srv and etc are bind mounts on /usr ... /etc: the paths are the real ones, and what linuxroot writes there is on the volume. Only a link at the top
 * (lib32 -> usr/lib32) needs a second place: the RAM root's goes with a restart, so the link is made on the volume's top as well (the kernel makes the RAM
 * root's again from it at the next start, mountpolicy.c), and the manifest lists both. */
#define OW_TOP "/.boundary/OutsideWorld"
static bool g_on_volume;

static void find_volume(void) {
    struct stat top, usr, root;
    g_on_volume = stat(OW_TOP, &top) == 0 && stat("/usr", &usr) == 0 && stat("/", &root) == 0 && top.st_dev == usr.st_dev && top.st_dev != root.st_dev;
}

/* PATH as the place the plan speaks of: the volume's link at the top ("/.boundary/OutsideWorld/lib32") is the RAM root's ("/lib32"); every other path is itself. */
static const char *plan_path(const char *path) {
    const size_t vl = sizeof OW_TOP - 1;
    return !strncmp(path, OW_TOP, vl) && path[vl] == '/' && path[vl + 1] && !strchr(path + vl + 1, '/') ? path + vl : path;
}

/* The same rules for a path the manifest names ("/usr/bin/ls", KIND 'f', 'l' or 'd'): `-d` removes nothing outside the places linuxroot may write, whatever the
 * file says. At the top that is a directory the plan writes (var, opt, srv; /usr and /etc are the system's and never made by linuxroot) or a link into usr/. */
static bool removable(const char *real, char kind) {
    const char *path = plan_path(real);
    if (path != real && kind != 'l') return false;                      /* on the volume's top linuxroot only ever makes links */
    if (path[0] != '/' || !path[1]) return false;
    char clean[4096];
    if (clean_name(path, clean, sizeof clean) < 0 || strcmp(clean, path + 1)) return false;
    if (!strchr(clean, '/')) {
        if (kind == 'd') return !strcmp(clean, "var") || !strcmp(clean, "opt") || !strcmp(clean, "srv");
        char t[256];
        ssize_t l = readlink(real, t, sizeof t - 1);
        if (kind != 'l' || l <= 0) return false;
        t[l] = 0;
        return classify(clean, '2', t) == C_WRITE;
    }
    return classify(clean, kind == 'l' ? '2' : '0', "") == C_WRITE;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------- the paths of this run
 * Every path written in this run, for a member that names it again (the later one wins, as with tar) and for a hard link (it may only name a file of this run). */

typedef struct SetNode { struct SetNode *next; int dirfix; char kind; char path[]; } SetNode;
static SetNode **g_set;
#define SET_BUCKETS 16384

static unsigned long set_hash(const char *s) {
    unsigned long h = 1469598103934665603ul;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ul;
    return h % SET_BUCKETS;
}

static SetNode *set_find(const char *p) {
    if (!g_set) return NULL;
    for (SetNode *n = g_set[set_hash(p)]; n; n = n->next) if (!strcmp(n->path, p)) return n;
    return NULL;
}

static SetNode *set_add(const char *p, char kind) {
    if (!g_set && !(g_set = calloc(SET_BUCKETS, sizeof *g_set))) return NULL;
    SetNode *n = malloc(sizeof *n + strlen(p) + 1);
    if (!n) return NULL;
    strcpy(n->path, p);
    n->kind = kind;
    n->dirfix = -1;
    unsigned long h = set_hash(p);
    n->next = g_set[h];
    g_set[h] = n;
    return n;
}

/* What one run of `linuxroot FILE` has done so far: the manifest's descriptor (and the error that stopped writing it), the counts for the summary, the directories made
 * (their mode, owner and time are set at the end), the last directory known to be a real one. */
typedef struct { char *path; unsigned mode; int64_t mtime; uint32_t uid, gid; } DirFix;

static struct {
    int mfd, merr;
    unsigned long files, links, dirs, specials, kept, unsafe, setid, setid_kept;
    uint64_t bytes;
    char shared[600], outside[600], fallbacks[200];
    int noutside;
    DirFix *dirs_made;
    int ndirs, capdirs;
    char lastdir[4096];
} U;

/* ---------------------------------------------------------------------------------------------------------------------------------------- accounts */

typedef struct { char name[32]; unsigned long id, gid; char *line; } Acct;          /* gid: a user's group; line: the archive's text (malloc'd) */
typedef struct { Acct *v; int n, cap; } Accts;

static void accts_add(Accts *l, const char *name, size_t nlen, unsigned long id, unsigned long gid, const char *line, size_t llen) {
    if (l->n == l->cap) {
        Acct *nv = realloc(l->v, (size_t)(l->cap = l->cap ? l->cap * 2 : 64) * sizeof *nv);
        if (!nv) return;
        l->v = nv;
    }
    Acct *a = &l->v[l->n++];
    snprintf(a->name, sizeof a->name, "%.*s", (int)(nlen < 31 ? nlen : 31), name);
    a->id = id;
    a->gid = gid;
    a->line = line ? strndup(line, llen) : NULL;
}

/* The accounts of a passwd (user) or group text: name, id (third field) and, for a user, the group (fourth). Lines that are not of that shape are passed over. */
static void parse_accounts(const char *text, bool user, Accts *out) {
    for (const char *p = text; p && *p;) {
        const char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        const char *f[5];
        int nf = 0;
        f[nf++] = p;
        for (size_t i = 0; i < ll && nf < 5; i++) if (p[i] == ':') f[nf++] = p + i + 1;
        if (nf >= (user ? 5 : 4) && f[1] - p > 1) {
            char *end;
            unsigned long id = strtoul(f[2], &end, 10), gid = 0;
            bool ok = end != f[2] && *end == ':';
            if (user && ok) { gid = strtoul(f[3], &end, 10); ok = end != f[3] && *end == ':'; }
            if (ok) accts_add(out, p, (size_t)(f[1] - p - 1), id, gid, p, ll);
        }
        p = nl ? nl + 1 : NULL;
    }
}

static const Acct *by_name(const Accts *l, const char *name) {
    for (int i = 0; i < l->n; i++) if (!strcmp(l->v[i].name, name)) return &l->v[i];
    return NULL;
}

static const Acct *by_id(const Accts *l, unsigned long id) {
    for (int i = 0; i < l->n; i++) if (l->v[i].id == id) return &l->v[i];
    return NULL;
}

/* A system account of the distribution: an id below 1000 other than root's, and nobody / nogroup (65534). Root and the people are TouhouOS's. */
static bool system_account(const Acct *a, bool user) {
    if (!strcmp(a->name, "root")) return false;
    if (!strcmp(a->name, user ? "nobody" : "nogroup")) return true;
    return a->id < 1000;
}

static char *slurp_file(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    char *d = kb_read_all(fd, len);
    close(fd);
    return d;
}

/* Is LINE, as one more line of /etc/NAME, well-formed by libgap's rules (etc_validate)? */
static bool line_ok(const char *name, const char *line, char *why, size_t wn) {
    char text[1200];
    int n = snprintf(text, sizeof text, "%s%s\n", strcmp(name, "group") ? "root:x:0:0:r:/:/s\n" : "", line);
    if (n <= 0 || n >= (int)sizeof text) { snprintf(why, wn, "it is too long"); return false; }
    return etc_validate(name, text, (size_t)n, why, wn) == 0;
}

typedef struct {
    Accts sys_pw, sys_gr, dist_pw, dist_gr, add_pw, add_gr;
    char skipped[4096];
    int nskipped;
} Plan;

static Plan g_plan;

static void skip_account(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void skip_account(const char *fmt, ...) {
    size_t used = strlen(g_plan.skipped);
    if (used + 200 >= sizeof g_plan.skipped) { g_plan.nskipped++; return; }
    if (used) { strcat(g_plan.skipped, ", "); used += 2; }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_plan.skipped + used, sizeof g_plan.skipped - used, fmt, ap);
    va_end(ap);
    g_plan.nskipped++;
}

/* Which of the archive's system accounts are added: those whose name and id are both free in TouhouOS's files (and among the ones added before them). A user whose
 * group id is a TouhouOS group of another name is left out too, so that no account of the distribution lands in a group of TouhouOS's people (Ubuntu's `users` is
 * gid 100, TouhouOS's `shrine`). An added group keeps only the members that are added users. */
static void plan_accounts(const char *dist_passwd, const char *dist_group) {
    size_t l;
    char *pw = slurp_file("/etc/passwd", &l), *gr = slurp_file("/etc/group", &l);
    parse_accounts(pw, true, &g_plan.sys_pw);
    parse_accounts(gr, false, &g_plan.sys_gr);
    free(pw);
    free(gr);
    parse_accounts(dist_passwd, true, &g_plan.dist_pw);
    parse_accounts(dist_group, false, &g_plan.dist_gr);
    char why[120];
    for (int i = 0; i < g_plan.dist_gr.n; i++) {
        const Acct *g = &g_plan.dist_gr.v[i];
        if (!system_account(g, false)) continue;
        const Acct *same = by_name(&g_plan.sys_gr, g->name), *taken = by_id(&g_plan.sys_gr, g->id);
        if (!taken) taken = by_id(&g_plan.add_gr, g->id);
        if (same && same->id == g->id) skip_account("group %s (TouhouOS has it already)", g->name);
        else if (same) skip_account("group %s (the name is TouhouOS's, gid %lu)", g->name, same->id);
        else if (by_name(&g_plan.add_gr, g->name)) skip_account("group %s (listed twice)", g->name);
        else if (taken) skip_account("group %s (gid %lu is %s's)", g->name, g->id, taken->name);
        else if (!line_ok("group", g->line, why, sizeof why)) skip_account("group %s (%s)", g->name, why);
        else accts_add(&g_plan.add_gr, g->name, strlen(g->name), g->id, 0, g->line, strlen(g->line));
    }
    for (int i = 0; i < g_plan.dist_pw.n; i++) {
        const Acct *u = &g_plan.dist_pw.v[i];
        if (!system_account(u, true)) continue;
        const Acct *same = by_name(&g_plan.sys_pw, u->name), *taken = by_id(&g_plan.sys_pw, u->id);
        if (!taken) taken = by_id(&g_plan.add_pw, u->id);
        const Acct *dg = by_id(&g_plan.dist_gr, u->gid), *tg = by_id(&g_plan.sys_gr, u->gid);
        if (same && same->id == u->id) skip_account("user %s (TouhouOS has it already)", u->name);
        else if (same) skip_account("user %s (the name is TouhouOS's, uid %lu)", u->name, same->id);
        else if (by_name(&g_plan.add_pw, u->name)) skip_account("user %s (listed twice)", u->name);
        else if (taken) skip_account("user %s (uid %lu is %s's)", u->name, u->id, taken->name);
        else if (u->gid == 0) skip_account("user %s (its group is root's, gid 0)", u->name);      /* like uid 0: never given to an added account (F16) */
        else if (tg && (!dg || strcmp(tg->name, dg->name))) skip_account("user %s (its group, gid %lu, is TouhouOS's %s)", u->name, u->gid, tg->name);
        else if (!line_ok("passwd", u->line, why, sizeof why)) skip_account("user %s (%s)", u->name, why);
        else accts_add(&g_plan.add_pw, u->name, strlen(u->name), u->id, u->gid, u->line, strlen(u->line));
    }
    for (int i = 0; i < g_plan.add_gr.n; i++) {                          /* members: only the users that come with the group's distribution */
        Acct *g = &g_plan.add_gr.v[i];
        const char *c = g->line;
        for (int k = 0; k < 3 && c; k++) c = strchr(c + 1, ':');
        if (!c) continue;
        char *out = malloc((size_t)(c - g->line) + strlen(c) + 2), *o;
        if (!out) continue;
        memcpy(out, g->line, (size_t)(c - g->line) + 1);
        o = out + (c - g->line) + 1;
        bool first = true;
        for (const char *m = c + 1; *m;) {
            const char *e = strchr(m, ',');
            size_t ml = e ? (size_t)(e - m) : strlen(m);
            char name[32];
            snprintf(name, sizeof name, "%.*s", (int)(ml < 31 ? ml : 31), m);
            if (ml && by_name(&g_plan.add_pw, name)) {
                if (!first) *o++ = ',';
                memcpy(o, m, ml);
                o += ml;
                first = false;
            }
            m = e ? e + 1 : m + ml;
        }
        *o = 0;
        free(g->line);
        g->line = out;
    }
}

/* The owner a file of the distribution gets: its id when that id means the same account in the archive and in the system (root, or an account that was added, or
 * one both have under the same name); otherwise root, so that no file lands in the hands of one of TouhouOS's people by a clash of numbers. */
static uint32_t owner(uint32_t id, bool user) {
    if (id == 0) return 0;
    const Accts *add = user ? &g_plan.add_pw : &g_plan.add_gr, *sys = user ? &g_plan.sys_pw : &g_plan.sys_gr, *dist = user ? &g_plan.dist_pw : &g_plan.dist_gr;
    if (by_id(add, id)) return id;
    const Acct *s = by_id(sys, id), *d = by_id(dist, id);
    return s && d && !strcmp(s->name, d->name) ? id : 0;
}

/* Appends the added accounts to the live group, shadow and passwd (etc_commit_ram: checked by etc_validate, in RAM only) and lists them in the manifest.
 * passwd comes last, as adduser does it: a run that stops in between leaves at most a line nobody refers to, never a user without a shadow line
 * (docs/reviews/2026-12-01-unify.md, F6). */
static void record(const char *kind, const char *path);
static int add_accounts(void) {
    if (!g_plan.add_pw.n && !g_plan.add_gr.n) return 0;
    const char *names[3] = { "group", "shadow", "passwd" };
    for (int f = 0; f < 3; f++) {
        Accts *l = f == 0 ? &g_plan.add_gr : &g_plan.add_pw;
        if (!l->n) continue;
        size_t len = 0;
        char *old = slurp_file(etc_live_path(names[f]), &len);
        if (!old) { kb_error("cannot read %s: %s", etc_live_path(names[f]), strerror(errno)); return -1; }
        size_t cap = len + 2 + (size_t)l->n * 300;
        for (int i = 0; i < l->n; i++) cap += strlen(l->v[i].line);
        char *text = malloc(cap);
        if (!text) { free(old); return -1; }
        size_t n = 0;
        memcpy(text, old, len);
        n = len;
        if (n && text[n - 1] != '\n') text[n++] = '\n';
        for (int i = 0; i < l->n; i++) {
            if (f == 1) n += (size_t)snprintf(text + n, cap - n, "%s:!:19000:0:99999:7:::\n", l->v[i].name);       /* locked: no password logs in */
            else n += (size_t)snprintf(text + n, cap - n, "%s\n", l->v[i].line);
        }
        if (f < 2) {                                                    /* listed before they exist: a run cut short between the two leaves no account -d and the volume do not know */
            for (int i = 0; i < l->n; i++) {
                char line[80];
                snprintf(line, sizeof line, "%s %lu", l->v[i].name, l->v[i].id);
                record(f == 0 ? "group" : "user", line);
            }
        }
        int rc = U.merr ? -1 : etc_commit_ram(names[f], text, n);
        free(old);
        free(text);
        if (rc < 0) { kb_error("the accounts were not added to %s: %s", etc_live_path(names[f]), U.merr ? "the manifest cannot be written" : etc_note()); return -1; }
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------- unpacking */

/* One line of the manifest, written at once: a run that is cut short (out of memory, a power cut of a machine that has a disk later) still lists what it wrote. */
static void record(const char *kind, const char *path) {
    char line[4200];
    int n = snprintf(line, sizeof line, "%s %s\n", kind, path);
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    for (int done = 0; done < n;) {
        ssize_t w = write(U.mfd, line + done, (size_t)(n - done));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { U.merr = errno ? errno : EIO; return; }
        done += (int)w;
    }
}

/* Adds ITEM to the list of names in BUF (separated by spaces) unless it is there already; " ..." once the list is full. */
static void say_list(char *buf, size_t cap, const char *item) {
    size_t il = strlen(item);
    for (const char *p = buf; (p = strstr(p, item)); p += il)
        if ((p == buf || p[-1] == ' ') && (p[il] == 0 || p[il] == ' ')) return;
    size_t used = strlen(buf);
    if (used + il + 6 >= cap) { if (!strstr(buf, " ...")) strlcat(buf, " ...", cap); return; }
    if (used) strlcat(buf, " ", cap);
    strlcat(buf, item, cap);
}

/* A directory linuxroot made: listed in the manifest now, its mode, owner and time set at the end (it stays writable until everything below it is in place). */
static int made_dir(const char *path, unsigned mode, int64_t mtime, uint32_t uid, uint32_t gid) {
    SetNode *n = set_find(path);
    if (!n && !(n = set_add(path, 'd'))) return -1;
    if (U.ndirs == U.capdirs) {
        DirFix *nv = realloc(U.dirs_made, (size_t)(U.capdirs = U.capdirs ? U.capdirs * 2 : 256) * sizeof *nv);
        if (!nv) return -1;
        U.dirs_made = nv;
    }
    n->dirfix = U.ndirs;
    U.dirs_made[U.ndirs++] = (DirFix){ strdup(path), mode, mtime, uid, gid };
    U.dirs++;
    record("dir", path);
    return 0;
}

/* Makes sure every directory above PATH ("/usr/lib/x/libc.so.6") is a real directory; the missing ones are made (0755 until the archive says otherwise). Nothing is
 * written through a symbolic link: a parent that is a link or a file stops the member. 0, or -1 with the reason in why. */
static int parents(const char *path, char *why, size_t wn) {
    char tmp[4096];
    strlcpy(tmp, path, sizeof tmp);
    char *last = strrchr(tmp, '/');
    if (!last || last == tmp) return 0;
    *last = 0;
    if (!strcmp(tmp, U.lastdir)) return 0;
    for (char *s = tmp + 1;; s++) {
        if (*s && *s != '/') continue;
        char c = *s;
        *s = 0;
        struct stat st;
        if (lstat(tmp, &st) == 0) {
            if (S_ISLNK(st.st_mode)) { snprintf(why, wn, "%s is a symbolic link", tmp); return -1; }
            if (!S_ISDIR(st.st_mode)) { snprintf(why, wn, "%s is not a directory", tmp); return -1; }
        } else if (errno == ENOENT) {
            if (mkdir(tmp, 0700) < 0) { snprintf(why, wn, "cannot make %s: %s", tmp, strerror(errno)); return -1; }
            if (made_dir(tmp, 0755, time(NULL), 0, 0) < 0) { snprintf(why, wn, "out of memory"); return -1; }
        } else {
            snprintf(why, wn, "%s: %s", tmp, strerror(errno));
            return -1;
        }
        *s = c;
        if (!c) break;
    }
    strlcpy(U.lastdir, tmp, sizeof U.lastdir);
    return 0;
}

/* The mode a file of the archive gets (docs/UNIFIED_ROOT.md, "State: Linux privileges"): its set-user-ID bit stays when the file keeps the owner the archive gives it
 * (root, or a system account linuxroot merged under the same id: owner() did not have to hand it to root), and its set-group-ID bit likewise for the group; a
 * bit whose owner or group was replaced is dropped, so that no file becomes set-user-ID root by a clash of numbers. Since 2026-12-08 the kernel honours the
 * bits for the Linux personality too (su, sudo, passwd of the distribution); before, every bit was dropped. */
static unsigned final_mode(unsigned mode, uint32_t uid, uint32_t gid, bool dir) {
    unsigned keep = mode & 07777 & ~06000u;
    if ((mode & 04000) && !dir && owner(uid, true) == uid) keep |= 04000;
    if ((mode & 02000) && owner(gid, false) == gid) keep |= 02000;
    if (keep & 06000) U.setid_kept++;
    if ((mode & 06000) & ~keep) U.setid++;
    return keep;
}

/* May the member replace what is at PATH? Only a file of this run (an archive that names it twice: the later one wins) and TouhouOS's two fallbacks may be replaced. */
static bool replaceable(const char *path, const struct stat *st) {
    if (S_ISDIR(st->st_mode)) return false;
    SetNode *n = set_find(path);
    if (n && n->kind != 'd') return true;
    for (int i = 0; i < 2; i++) {
        if (strcmp(plan_path(path), FALLBACK[i][0]) || !S_ISLNK(st->st_mode)) continue;
        char t[256];
        ssize_t l = readlink(path, t, sizeof t - 1);
        if (l > 0 && (t[l] = 0, !strncmp(t, "/ScarletDevilMansion/", 21))) {
            record("fallback", path);
            say_list(U.fallbacks, sizeof U.fallbacks, FALLBACK[i][0]);
            return true;
        }
    }
    return false;
}

/* Writes one member. 0, or -1 when the unpacking has to stop (a damaged archive, a write error: *fatal says why). */
/* A link at the top (lib32 -> usr/lib32, the RAM root's made already) on the volume's top too, with the root on disk: it outlives a restart there (find_volume). */
static void top_link_on_volume(const Member *m, const char *clean) {
    char vpath[600];
    snprintf(vpath, sizeof vpath, OW_TOP "/%s", clean);
    struct stat st;
    if (lstat(vpath, &st) == 0) {
        char t[256];
        ssize_t l = S_ISLNK(st.st_mode) ? readlink(vpath, t, sizeof t - 1) : -1;
        if (l > 0 && (t[l] = 0, !strcmp(t, m->link))) {                  /* the same link from an earlier run (its -d left it, or it was made by hand): listed, kept */
            if (!set_find(vpath)) { set_add(vpath, 'l'); record("link", vpath); }
            return;
        }
        printf("linuxroot: kept %s: it was there before (the link /%s is in RAM only, until the next start)\n", vpath, clean);
        U.kept++;
        return;
    }
    if (symlink(m->link, vpath) < 0) { printf("linuxroot: the link /%s is in RAM only (cannot make %s: %s)\n", clean, vpath, strerror(errno)); U.kept++; return; }
    if (!set_find(vpath)) { set_add(vpath, 'l'); record("link", vpath); }
}

static int unpack_member(Arc *a, Member *m, const char *clean, char *fatal, size_t fn) {
    char path[4100], why[300];
    snprintf(path, sizeof path, "/%s", clean);
    const bool top_link = g_on_volume && m->type == '2' && !strchr(clean, '/');     /* lib32 -> usr/lib32 (classify let only such links through at the top) */
    int skip = 1;
    if (m->type != '5' && parents(path, why, sizeof why) < 0) {
        printf("linuxroot: skipped %s: %s\n", clean, why);
        U.kept++;
    } else if (m->type == '5') {
        struct stat st;
        if (parents(path, why, sizeof why) < 0) { printf("linuxroot: skipped %s: %s\n", clean, why); U.kept++; }
        else if (lstat(path, &st) == 0) {
            SetNode *n = set_find(path);
            if (!S_ISDIR(st.st_mode)) { printf("linuxroot: kept %s: the archive has a directory there\n", path); U.kept++; }
            else if (n && n->dirfix >= 0) {                              /* made earlier in this run as a parent: the archive's own mode and time apply */
                DirFix *d = &U.dirs_made[n->dirfix];
                d->mode = m->mode;
                d->mtime = m->mtime;
                d->uid = owner(m->uid, true);
                d->gid = owner(m->gid, false);
            }                                                           /* else the system's own directory (/usr, /etc, /var ...): left as it is */
        } else if (mkdir(path, 0700) < 0) {
            snprintf(fatal, fn, "cannot make %s: %s", path, strerror(errno));
            return -1;
        } else if (made_dir(path, m->mode, m->mtime, owner(m->uid, true), owner(m->gid, false)) < 0) {
            snprintf(fatal, fn, "out of memory");
            return -1;
        }
    } else if (m->type == '3' || m->type == '4' || m->type == '6') {
        printf("linuxroot: skipped %s: a device node or a pipe cannot be unpacked\n", clean);
        U.specials++;
    } else {
        /* A hard link may only name a regular file this run unpacked, and is looked at before anything at its own path goes (a hard
         * link to its own name is the file that is there already: docs/reviews/2026-12-01-unify.md, F7). */
        char target[4100] = "";
        bool no_target = false;
        if (m->type == '1') {
            char tclean[4096];
            SetNode *t = NULL;
            struct stat ts;
            if (clean_name(m->link, tclean, sizeof tclean) == 0) { snprintf(target, sizeof target, "/%s", tclean); t = set_find(target); }
            if (t && t->kind == 'f' && !strcmp(target, path)) {            /* a hard link to its own name: the file is there already */
                if (member_data(a, m, -1, NULL, 0) < 0) { snprintf(fatal, fn, "the archive ends in the middle of %s", clean); return -1; }
                return 0;
            }
            if (!t || t->kind != 'f' || lstat(target, &ts) < 0 || !S_ISREG(ts.st_mode)) {
                printf("linuxroot: skipped %s: a hard link to %s, which is not a file this archive unpacked\n", clean, m->link);
                U.kept++;
                no_target = true;
            }
        }
        struct stat st;
        int exists = !no_target && lstat(path, &st) == 0;
        if (no_target) {
            /* the member is skipped; whatever is at its path stays */
        } else if (exists && !replaceable(path, &st)) {
            printf("linuxroot: kept %s: it was there before\n", path);
            U.kept++;
        } else {
            if (exists && unlink(path) < 0) { snprintf(fatal, fn, "cannot replace %s: %s", path, strerror(errno)); return -1; }
            SetNode *again = set_find(path);                           /* named before in this run: listed once, its kind kept current */
            if (m->type == '2') {
                if (symlink(m->link, path) < 0) { snprintf(fatal, fn, "cannot make the link %s: %s", path, strerror(errno)); return -1; }
                struct timeval tv[2] = { { (time_t)m->mtime, 0 }, { (time_t)m->mtime, 0 } };
                lutimes(path, tv);
                if (again) again->kind = 'l';
                else { set_add(path, 'l'); record("link", path); U.links++; }
            } else if (m->type == '1') {
                if (link(target, path) < 0) {                           /* (no copy instead: it would read through whatever is there as root) */
                    printf("linuxroot: skipped %s: cannot link it to %s: %s\n", clean, target, strerror(errno));
                    U.kept++;
                } else if (again) again->kind = 'f';
                else { set_add(path, 'f'); record("file", path); U.files++; }
            } else {
                int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
                if (fd < 0) { snprintf(fatal, fn, "cannot make %s: %s", path, strerror(errno)); return -1; }
                if (again) again->kind = 'f';
                else { set_add(path, 'f'); record("file", path); U.files++; }     /* listed before its data: a run cut short in the middle still finds it */
                int rc = member_data(a, m, fd, NULL, 0);
                int e = errno;
                close(fd);
                if (rc == -1) { snprintf(fatal, fn, "the archive ends in the middle of %s", clean); return -1; }
                if (rc == -2) { snprintf(fatal, fn, "cannot write %s: %s", path, strerror(e)); return -1; }
                skip = 0;
                U.bytes += m->size;
                chown(path, owner(m->uid, true), owner(m->gid, false));                 /* the owner first: a chown may clear set-id bits (chown(2)) */
                chmod(path, final_mode(m->mode, m->uid, m->gid, false));
                struct timeval tv[2] = { { (time_t)m->mtime, 0 }, { (time_t)m->mtime, 0 } };
                utimes(path, tv);
            }
        }
    }
    if (top_link) top_link_on_volume(m, clean);
    if (skip && member_data(a, m, -1, NULL, 0) < 0) { snprintf(fatal, fn, "the archive ends in the middle of %s", clean); return -1; }
    if (U.merr) { snprintf(fatal, fn, "cannot write the manifest %s: %s", MANIFEST, strerror(U.merr)); return -1; }
    return 0;
}

/* The first pass: is the archive a merged-/usr distribution? Reads every header (and the archive's etc/passwd and etc/group, for the accounts) and writes nothing.
 * 0, or -1 with the reason printed. */
static int survey(const char *archive, char **passwd, char **group) {
    Arc a;
    if (arc_open(&a, archive) < 0) { kb_error("%s: %s", archive, strerror(errno)); return -1; }
    static Member m;
    const char *why = NULL;
    char clean[4096], bad[4200] = "";
    bool have_bin = false;
    int rc;
    while ((rc = next_member(&a, &m, &why)) > 0) {
        char *keep = NULL;
        if (clean_name(m.name, clean, sizeof clean) == 0 && clean[0]) {
            int c = classify(clean, m.type, m.link);
            if (c == C_UNMERGED && !bad[0]) {
                const char *s = strchr(clean, '/');
                if (s) snprintf(bad, sizeof bad, "%s is below %.*s, which is a directory in it", clean, (int)(s - clean), clean);
                else if (m.type == '2') snprintf(bad, sizeof bad, "%s is a link to %s", clean, m.link);
                else snprintf(bad, sizeof bad, "%s is a %s in it", clean, m.type == '5' ? "directory" : "file");
            }
            if (c == C_SYSLINK && !strcmp(clean, "bin")) have_bin = true;
            if ((m.type == '0' || m.type == '7') && m.size <= ETC_MAX_BYTES && (!strcmp(clean, "etc/passwd") || !strcmp(clean, "etc/group"))) {
                char **slot = clean[4] == 'p' ? passwd : group;
                free(*slot);
                keep = *slot = malloc((size_t)m.size + 1);
            }
        }
        if (member_data(&a, &m, -1, keep, keep ? (size_t)m.size + 1 : 0) < 0) { rc = -1; why = "the archive ends in the middle of a member"; break; }
    }
    if (rc == 0 && arc_finish(&a, &why) < 0) rc = -1;
    arc_close(&a);
    if (rc < 0) { kb_error("%s cannot be read: %s; nothing was written", archive, why ? why : "damaged"); return -1; }
    if (!bad[0] && !have_bin) snprintf(bad, sizeof bad, "it has no bin -> usr/bin link");
    if (bad[0]) {
        kb_error("%s is not laid out with merged /usr (%s): a distribution for this system has the links bin -> usr/bin, sbin -> usr/sbin, lib -> usr/lib and "
                 "lib64 -> usr/lib64, as the system itself has them; nothing was written", archive, bad);
        return -1;
    }
    return 0;
}

static void tally_outside(const char *clean) {
    char top[64];
    const char *s = strchr(clean, '/');
    snprintf(top, sizeof top, "%.*s", (int)(s ? s - clean : (long)strlen(clean)), clean);
    say_list(U.outside, sizeof U.outside, top);
    U.noutside++;
}

/* The distribution writes the password hashes TouhouOS checks (docs/UNIFIED_ROOT.md, "State: Linux privileges"): /etc/login.defs says ENCRYPT_METHOD SHA512, and
 * pam_unix in /etc/pam.d/common-password says sha512 where Ubuntu (22.04 on) says yescrypt, so that both sides' passwd and the distribution's su, sudo and login keep
 * one kind of hash in the shared /etc/shadow: SHA-512 crypt ($6$), which libgap reads and writes (crypto.c). Only a file of this run is changed (one that was there
 * before is the system's); the result is said in one line. */
static bool rewrite_lines(const char *path, char *(*fix)(const char *line, size_t len, bool *changed), bool *changed) {
    size_t len = 0;
    char *old = slurp_file(path, &len);
    if (!old) return false;
    size_t cap = len * 2 + 64, o = 0;
    char *text = malloc(cap);
    if (!text) { free(old); return false; }
    for (size_t i = 0; i < len;) {
        const char *line = old + i, *nl = memchr(line, '\n', len - i);
        size_t ll = nl ? (size_t)(nl - line) : len - i;
        char *fixed = fix(line, ll, changed);
        size_t fl = fixed ? strlen(fixed) : ll;
        if (o + fl + 2 > cap) break;
        memcpy(text + o, fixed ? fixed : line, fl);
        o += fl;
        text[o++] = '\n';
        free(fixed);
        i += ll + (nl ? 1 : 0);
    }
    struct stat st;
    bool ok = true;
    if (*changed && stat(path, &st) == 0) {
        char tmp[300];
        snprintf(tmp, sizeof tmp, "%s.linuxroot-new", path);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, st.st_mode & 07777);
        ok = fd >= 0 && write(fd, text, o) == (ssize_t)o;
        if (fd >= 0) close(fd);
        ok = ok && rename(tmp, path) == 0;
        if (!ok) unlink(tmp);
    }
    free(old);
    free(text);
    return ok;
}

static char *fix_login_defs(const char *line, size_t len, bool *changed) {
    const char *p = line;
    while (p < line + len && (*p == ' ' || *p == '\t')) p++;
    if ((size_t)(line + len - p) < 15 || strncmp(p, "ENCRYPT_METHOD", 14) || (p[14] != ' ' && p[14] != '\t')) return NULL;
    const char *v = p + 14;
    while (v < line + len && (*v == ' ' || *v == '\t')) v++;
    if ((size_t)(line + len - v) == 6 && !strncmp(v, "SHA512", 6)) return NULL;
    *changed = true;
    return strdup("ENCRYPT_METHOD SHA512");
}

static char *fix_common_password(const char *line, size_t len, bool *changed) {
    char buf[1024];
    if (len >= sizeof buf || line[0] == '#') return NULL;
    memcpy(buf, line, len);
    buf[len] = 0;
    if (!strstr(buf, "pam_unix.so")) return NULL;
    static const char *const others[] = { " gost_yescrypt", " yescrypt", " sha256", " md5", " bigcrypt", " blowfish" };
    char out[1100];
    size_t o = 0;
    bool any = false, has = false;
    for (const char *p = buf; *p;) {                                   /* every hashing word of pam_unix becomes sha512 (once) */
        bool hit = false;
        for (unsigned k = 0; k < sizeof others / sizeof others[0]; k++) {
            size_t kl = strlen(others[k]);
            if (!strncmp(p, others[k], kl) && (p[kl] == 0 || p[kl] == ' ' || p[kl] == '\t')) {
                if (!has) { memcpy(out + o, " sha512", 7); o += 7; has = true; }
                p += kl;
                hit = any = true;
                break;
            }
        }
        if (!hit) {
            if (!strncmp(p, " sha512", 7) && (p[7] == 0 || p[7] == ' ' || p[7] == '\t')) has = true;
            out[o++] = *p++;
        }
    }
    out[o] = 0;
    if (!any) return NULL;
    *changed = true;
    return strdup(out);
}

static void use_sha512(void) {
    static const struct { const char *path; char *(*fix)(const char *, size_t, bool *); } files[] = {
        { "/etc/login.defs", fix_login_defs }, { "/etc/pam.d/common-password", fix_common_password } };
    char said[200] = "";
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
        SetNode *n = set_find(files[i].path);
        if (!n || n->kind != 'f') continue;                             /* not written by this run: the system's file, left alone */
        bool changed = false;
        if (rewrite_lines(files[i].path, files[i].fix, &changed) && changed) say_list(said, sizeof said, files[i].path);
    }
    if (said[0]) printf("linuxroot: the distribution writes SHA-512 crypt hashes ($6$), which TouhouOS checks too: %s\n", said);
}

static void finish_dirs(void) {
    for (int i = U.ndirs - 1; i >= 0; i--) {                            /* deepest first: a directory's own time is set after its children are in place */
        DirFix *d = &U.dirs_made[i];
        chown(d->path, d->uid, d->gid);
        chmod(d->path, final_mode(d->mode, d->uid, d->gid, true));             /* (the ids here are the ones owner() gave) */
        struct timeval tv[2] = { { (time_t)d->mtime, 0 }, { (time_t)d->mtime, 0 } };
        utimes(d->path, tv);
    }
}

static int make_manifest_dirs(void) {
    const char *dirs[] = { "/var", "/var/lib", "/var/lib/touhouos" };  /* (on the volume with the root on disk: /var is its var) */
    bool made[3] = { false, false, false };
    for (int i = 0; i < 3; i++) {
        if (mkdir(dirs[i], 0755) == 0) made[i] = true;
        else if (errno != EEXIST) { kb_error("cannot make %s: %s", dirs[i], strerror(errno)); return -1; }
    }
    U.mfd = open(MANIFEST, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (U.mfd < 0) { kb_error("cannot make %s: %s", MANIFEST, strerror(errno)); return -1; }
    chmod(MANIFEST, 0644);                                              /* anyone may ask `linuxroot` what is installed */
    if (write(U.mfd, MANIFEST_HEAD "\n", sizeof MANIFEST_HEAD) != (ssize_t)sizeof MANIFEST_HEAD) { kb_error("cannot write %s: %s", MANIFEST, strerror(errno)); return -1; }
    for (int i = 0; i < 3; i++) if (made[i]) { set_add(dirs[i], 'd'); record("dir", dirs[i]); U.dirs++; }
    return 0;
}

/* Will the kernel take the member's path (and a link's text)? The archive reader keeps names of up to 4095 bytes, the system takes 255
 * a name and 1023 a path: a member beyond that is skipped with a line, as an unsafe name is, instead of stopping the unpacking half way
 * (docs/reviews/2026-12-01-unify.md, F10). NULL, or why not. */
static const char *too_long(const char *clean, const Member *m) {
    if (strlen(clean) + 1 > PATH_MAX - 1) return "its path is longer than the system takes (1023 bytes)";
    for (const char *p = clean; *p;) {
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l > NAME_MAX) return "a name in its path is longer than the system takes (255 bytes)";
        p += l + (e ? 1 : 0);
    }
    if (m->type == '2' && strlen(m->link) > PATH_MAX - 1) return "the text of the link is longer than the system takes (1023 bytes)";
    return NULL;
}

static int install(const char *archive) {
    char abs[4096] = "";
    if (archive[0] != '/' && getcwd(abs, sizeof abs - 2)) strlcat(abs, "/", sizeof abs);
    strlcat(abs, archive, sizeof abs);
    if (strchr(abs, '\n')) {                                            /* the manifest is one entry per line (F11 of the review) */
        kb_error("the archive's path has a newline in it, which the manifest cannot hold: rename it or its directory; nothing was written");
        return 1;
    }
    char *dist_passwd = NULL, *dist_group = NULL;
    if (survey(archive, &dist_passwd, &dist_group) < 0) return 1;
    plan_accounts(dist_passwd ? dist_passwd : "", dist_group ? dist_group : "");
    free(dist_passwd);
    free(dist_group);
    if (make_manifest_dirs() < 0) return 1;
    record("archive", abs);
    char when[32];
    snprintf(when, sizeof when, "%ld", (long)time(NULL));
    record("time", when);

    Arc a;
    if (arc_open(&a, archive) < 0) { kb_error("%s: %s", archive, strerror(errno)); return 1; }
    static Member m;
    const char *why = NULL;
    char clean[4096], fatal[400] = "";
    int rc;
    while ((rc = next_member(&a, &m, &why)) > 0) {
        bool skip = true;
        const char *tl;
        if (m.toolong || clean_name(m.name, clean, sizeof clean) < 0) {
            printf("linuxroot: skipped %.200s: an unsafe name (a '..' or a newline in it, or longer than 4095 bytes)\n", m.name);
            U.unsafe++;
        } else if (clean[0]) {
            int c = classify(clean, m.type, m.link);
            if (c == C_SHARED) say_list(U.shared, sizeof U.shared, clean);
            else if (c == C_OUTSIDE) tally_outside(clean);
            else if (c == C_WRITE && (tl = too_long(clean, &m))) { printf("linuxroot: skipped %.120s%s: %s\n", clean, strlen(clean) > 120 ? "..." : "", tl); U.unsafe++; }
            else if (c == C_WRITE) skip = false;                        /* C_SYSLINK: the system's own link, which is the same */
        }
        if (skip) {
            if (member_data(&a, &m, -1, NULL, 0) < 0) { snprintf(fatal, sizeof fatal, "the archive ends in the middle of %s", clean); rc = -1; break; }
            continue;
        }
        if (unpack_member(&a, &m, clean, fatal, sizeof fatal) < 0) { rc = -1; break; }
    }
    if (rc == 0 && arc_finish(&a, &why) < 0) rc = -1;                  /* (the first pass saw it whole: a file that changed since) */
    arc_close(&a);
    finish_dirs();
    if (rc < 0 || fatal[0]) {
        kb_error("unpacking %s stopped: %s; what was written is listed in %s, and linuxroot -d removes it", archive, fatal[0] ? fatal : why ? why : "damaged archive", MANIFEST);
        close(U.mfd);
        return 1;
    }
    if (add_accounts() < 0) {
        kb_error("the files are in place, but not the accounts; linuxroot -d removes what was written");
        close(U.mfd);
        return 1;
    }
    use_sha512();
    char done[160];
    snprintf(done, sizeof done, "%lu %lu %lu %d %d", U.files, U.links, U.dirs, g_plan.add_pw.n, g_plan.add_gr.n);
    record("done", done);
    close(U.mfd);
    if (U.merr) { kb_error("cannot write the manifest %s: %s", MANIFEST, strerror(U.merr)); return 1; }

    if (U.shared[0]) printf("linuxroot: left out, shared with TouhouOS (docs/UNIFIED_ROOT.md, rule 4): %s\n", U.shared);
    if (U.outside[0]) printf("linuxroot: left out, never written by a distribution: %s (%d entries)\n", U.outside, U.noutside);
    if (U.fallbacks[0]) printf("linuxroot: %s: the distribution's now (TouhouOS's fallbacks come back with linuxroot -d)\n", U.fallbacks);
    if (g_plan.add_pw.n || g_plan.add_gr.n) {
        printf("linuxroot: accounts added %s (never kept on the HUMANVILLAGE volume): %d users,", g_on_volume ? "on the OUTSIDEWORLD volume" : "in RAM only", g_plan.add_pw.n);
        for (int i = 0; i < g_plan.add_pw.n; i++) printf(" %s", g_plan.add_pw.v[i].name);
        printf("; %d groups,", g_plan.add_gr.n);
        for (int i = 0; i < g_plan.add_gr.n; i++) printf(" %s", g_plan.add_gr.v[i].name);
        printf("\n");
    }
    if (g_plan.nskipped) printf("linuxroot: accounts skipped: %s\n", g_plan.skipped);
    char size[24];
    if (U.bytes < 1024) snprintf(size, sizeof size, "%lu bytes", (unsigned long)U.bytes);
    else kb_format_size(U.bytes, size, sizeof size);
    printf("linuxroot: %s unpacked into /%s: %lu files, %lu symbolic links, %lu directories, %s of data; set-id files kept: %lu, set-id bits dropped: %lu%s%s\n",
           archive, g_on_volume ? " (on the OUTSIDEWORLD volume: it outlives a restart)" : "", U.files, U.links, U.dirs, size, U.setid_kept, U.setid,
           U.kept ? "; some paths kept, see above" : "",
           U.specials ? "; special files skipped" : "");
    return 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------- the manifest, read */

typedef struct {
    char **paths;                                                       /* "f/usr/bin/ls", "l/usr/bin/sh", "d/usr/lib/x" ... in the order written */
    int n, cap;
    Accts users, groups;
    char archive[4096];
    long when;
    bool done;
} Manifest;

static int read_manifest(Manifest *mf) {
    memset(mf, 0, sizeof *mf);
    FILE *f = fopen(MANIFEST, "r");
    if (!f) return -1;
    static char line[8200];
    bool first = true;
    while (fgets(line, sizeof line, f)) {
        size_t l = strlen(line);
        if (l && line[l - 1] == '\n') line[--l] = 0;
        if (first) {
            first = false;
            if (strcmp(line, MANIFEST_HEAD)) { fclose(f); errno = EINVAL; return -1; }
            continue;
        }
        char *sp = strchr(line, ' ');
        if (!sp) continue;
        *sp = 0;
        const char *kind = line, *rest = sp + 1;
        if (!strcmp(kind, "archive")) strlcpy(mf->archive, rest, sizeof mf->archive);
        else if (!strcmp(kind, "time")) mf->when = atol(rest);
        else if (!strcmp(kind, "done")) mf->done = true;
        else if (!strcmp(kind, "user") || !strcmp(kind, "group")) {
            char name[32];
            unsigned long id;
            if (sscanf(rest, "%31s %lu", name, &id) == 2) accts_add(kind[0] == 'u' ? &mf->users : &mf->groups, name, strlen(name), id, 0, NULL, 0);
        } else if (!strcmp(kind, "file") || !strcmp(kind, "link") || !strcmp(kind, "dir")) {
            if (mf->n == mf->cap) {
                char **nv = realloc(mf->paths, (size_t)(mf->cap = mf->cap ? mf->cap * 2 : 1024) * sizeof *nv);
                if (!nv) break;
                mf->paths = nv;
            }
            char *p = malloc(strlen(rest) + 2);
            if (!p) break;
            p[0] = kind[0];
            strcpy(p + 1, rest);
            mf->paths[mf->n++] = p;
        }
    }
    fclose(f);
    return 0;
}

/* Could linuxroot have added this account of the manifest (F9 of docs/reviews/2026-12-08-phase4.md)? The merge (plan_accounts) adds a distribution's system
 * accounts only (system_account: an id below 1000 other than root's, and nobody / nogroup), never one whose name or id TouhouOS's files have. The manifest is a
 * file on the volume, and whatever it lists, -d takes none of TouhouOS's accounts out: never root (by name or by id 0), never an id of the people's range
 * (ETC_KEPT_ID_MIN to ETC_KEPT_ID_MAX), never TouhouOS's seat group shrine (gid 100, initrd/etc/group). */
static bool added_by_linuxroot(const Acct *a, bool user) {
    if (!strcmp(a->name, "root") || a->id == 0) return false;
    if (a->id >= ETC_KEPT_ID_MIN && a->id <= ETC_KEPT_ID_MAX) return false;
    if (!user && (!strcmp(a->name, "shrine") || a->id == 100)) return false;
    return system_account(a, user);
}

/* Takes the accounts the manifest lists out of passwd, group and shadow again, those linuxroot can have added (added_by_linuxroot; the others go to FOREIGN, a list
 * of FCAP bytes, and stay): a passwd or group line whose name and id are the listed ones, and the shadow line of a listed user that has no passwd line any more. In RAM
 * only, like their coming. 0, or -1 (said). */
static int remove_accounts(const Manifest *manifest, int *users, int *groups, char *foreign, size_t fcap) {
    const char *names[3] = { "passwd", "group", "shadow" };
    *users = *groups = 0;
    Manifest own = { 0 };                                               /* the manifest's accounts that linuxroot can have added: the only ones taken out */
    const Manifest *mf = &own;
    for (int k = 0; k < 2; k++) {
        const Accts *l = k ? &manifest->groups : &manifest->users;
        for (int i = 0; i < l->n; i++) {
            const Acct *a = &l->v[i];
            if (added_by_linuxroot(a, k == 0)) { accts_add(k ? &own.groups : &own.users, a->name, strlen(a->name), a->id, 0, NULL, 0); continue; }
            char item[64];
            snprintf(item, sizeof item, "%s:%s:%lu", k ? "group" : "user", a->name, a->id);
            say_list(foreign, fcap, item);
        }
    }
    if (!mf->users.n && !mf->groups.n) return 0;
    char *pw_after = NULL;
    for (int f = 0; f < 3; f++) {
        size_t len = 0;
        char *old = slurp_file(etc_live_path(names[f]), &len);
        if (!old) { kb_error("cannot read %s: %s", etc_live_path(names[f]), strerror(errno)); free(pw_after); free(own.users.v); free(own.groups.v); return -1; }
        char *out = malloc(len + 2);
        size_t o = 0;
        int removed = 0;
        for (size_t i = 0; out && i < len;) {
            const char *line = old + i, *nl = memchr(line, '\n', len - i);
            size_t ll = nl ? (size_t)(nl - line) + 1 : len - i;
            const char *c1 = memchr(line, ':', ll);
            bool drop = false;
            if (c1) {
                char name[32];
                snprintf(name, sizeof name, "%.*s", (int)((size_t)(c1 - line) < 31 ? (size_t)(c1 - line) : 31), line);
                if (f == 2) {
                    if (by_name(&mf->users, name)) {
                        char key[40];
                        snprintf(key, sizeof key, "\n%s:", name);
                        drop = !pw_after || !strstr(pw_after, key);         /* pw_after starts with a newline: every line is "\nNAME:" */
                    }
                } else {
                    const Acct *a = by_name(f == 0 ? &mf->users : &mf->groups, name);
                    const char *c2 = memchr(c1 + 1, ':', ll - (size_t)(c1 - line) - 1);
                    if (a && c2) { char *end; unsigned long id = strtoul(c2 + 1, &end, 10); drop = end != c2 + 1 && *end == ':' && id == a->id; }
                }
            }
            if (drop) removed++;
            else { memcpy(out + o, line, ll); o += ll; }
            i += ll;
        }
        if (f == 0 && out) {                                            /* the passwd that will be: shadow keeps the lines of users that are still in it */
            pw_after = malloc(o + 2);
            if (pw_after) { pw_after[0] = '\n'; memcpy(pw_after + 1, out, o); pw_after[o + 1] = 0; }
        }
        int rc = 0;
        if (!out) rc = -1;
        else if (removed) rc = etc_commit_ram(names[f], out, o);
        free(old);
        free(out);
        if (rc < 0) { kb_error("cannot take the distribution's accounts out of %s: %s", etc_live_path(names[f]), out ? etc_note() : "out of memory"); free(pw_after); free(own.users.v); free(own.groups.v); return -1; }
        if (f == 0) *users = removed;
        if (f == 1) *groups = removed;
    }
    free(pw_after);
    free(own.users.v);
    free(own.groups.v);
    return 0;
}

/* Enters the directory that holds PATH ("/usr/lib/x/libc.so.6": /usr/lib/x) without following a link anywhere on the way: each component
 * is looked at with lstat and must be a directory, is entered with chdir, and the directory entered must be the one looked at (device and
 * inode), so a component swapped for a link in between is not followed either. -d removes what lies below one of the distribution's
 * directories, never what a link that took a directory's place leads to (docs/reviews/2026-12-01-unify.md, F5). The last name in *last;
 * 0, or -1 (errno ENOENT: a component is gone; ELOOP: a link or something else stands where a directory was). */
static int enter_parent(const char *path, const char **last) {
    if (path[0] != '/' || chdir("/") < 0) { errno = EINVAL; return -1; }
    const char *p = path + 1;
    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash) { *last = p; return *p ? 0 : (errno = EINVAL, -1); }
        char comp[NAME_MAX + 1];
        size_t l = (size_t)(slash - p);
        if (l == 0 || l > NAME_MAX) { errno = EINVAL; return -1; }
        memcpy(comp, p, l);
        comp[l] = 0;
        struct stat a, b;
        if (lstat(comp, &a) < 0) return -1;
        if (!S_ISDIR(a.st_mode)) { errno = ELOOP; return -1; }
        if (chdir(comp) < 0 || stat(".", &b) < 0) return -1;
        if (a.st_dev != b.st_dev || a.st_ino != b.st_ino) { errno = ELOOP; return -1; }
        p = slash + 1;
    }
}

static int uninstall(void) {
    Manifest mf;
    if (read_manifest(&mf) < 0) {
        if (errno == EINVAL) { kb_error("%s is not a manifest of linuxroot: nothing was removed", MANIFEST); return 1; }
        if (root_mounted()) {
            struct statfs sf;
            if (statfs(LINUX_ROOT, &sf) == 0 && strcmp(sf.f_fstypename, "tmpfs"))      /* a volume (ext4 on a disk, docs/EXT4.md) is no unpacked archive: nothing to empty, and it is read only */
                kb_error(LINUX_ROOT " is a %s volume, not an unpacked archive: there is nothing to empty (umount " LINUX_ROOT " detaches it)", sf.f_fstypename);
            else kb_error("no distribution is installed in /; " LINUX_ROOT " has a filesystem mounted on it (umount " LINUX_ROOT " detaches it)");
            return 1;
        }
        kb_error("no Linux distribution is installed: there is no %s", MANIFEST);
        return 1;
    }
    unsigned long files = 0, dirs = 0, gone = 0, refused = 0, moved = 0;
    char kept[700] = "";
    for (int i = mf.n - 1; i >= 0; i--) {                               /* the files and links first, newest first */
        const char *p = mf.paths[i] + 1, *name;
        if (mf.paths[i][0] == 'd') continue;
        if (!removable(p, mf.paths[i][0])) { refused++; continue; }
        if (enter_parent(p, &name) < 0) { if (errno == ENOENT) gone++; else moved++; continue; }
        struct stat st;
        if (lstat(name, &st) < 0) { gone++; continue; }
        if (S_ISDIR(st.st_mode)) { say_list(kept, sizeof kept, p); continue; }      /* a file of ours that someone replaced by a directory: not ours to empty */
        if (unlink(name) == 0) files++;
        else say_list(kept, sizeof kept, p);
    }
    chdir("/");
    int users = 0, groups = 0;
    char foreign[400] = "";
    if (remove_accounts(&mf, &users, &groups, foreign, sizeof foreign) < 0) { kb_error("the files are gone, the accounts are not: %s stays (linuxroot -d again tries once more)", MANIFEST); return 1; }
    for (int i = 0; i < 2; i++) {                                       /* rule 3: TouhouOS's fallbacks come back where the distribution's files were */
        struct stat st;
        if (lstat(FALLBACK[i][0], &st) < 0 && errno == ENOENT && symlink(FALLBACK[i][1], FALLBACK[i][0]) < 0)
            kb_error("cannot put the fallback %s -> %s back: %s", FALLBACK[i][0], FALLBACK[i][1], strerror(errno));
    }
    if (unlink(MANIFEST) < 0) { kb_error("cannot remove %s: %s", MANIFEST, strerror(errno)); return 1; }
    for (int i = mf.n - 1; i >= 0; i--) {                               /* the directories linuxroot made, deepest first: made after their parents, removed before them */
        const char *p = mf.paths[i] + 1, *name;
        if (mf.paths[i][0] != 'd') continue;
        if (!removable(p, 'd')) { refused++; continue; }
        if (enter_parent(p, &name) < 0) { if (errno == ENOENT) gone++; else moved++; continue; }
        struct stat st;
        if (lstat(name, &st) < 0) gone++;
        else if (!S_ISDIR(st.st_mode)) moved++;                         /* a link (or a file) where linuxroot made a directory: not what it made */
        else if (rmdir(name) == 0) dirs++;
        else if (errno == ENOENT) gone++;
        else say_list(kept, sizeof kept, p);
    }
    chdir("/");
    printf("linuxroot: removed %lu files and links, %lu directories, %d users and %d groups of %s; /usr/bin/sh and /usr/bin/env are TouhouOS's again\n", files, dirs, users,
           groups, mf.archive[0] ? mf.archive : "the distribution");
    if (gone) printf("linuxroot: %lu paths of the manifest were gone already\n", gone);
    if (refused) printf("linuxroot: %lu paths of the manifest lie outside the places a distribution is unpacked to: left alone\n", refused);
    if (moved) printf("linuxroot: %lu paths of the manifest lead through a symbolic link now, or are not what linuxroot made there: left alone\n", moved);
    if (kept[0]) printf("linuxroot: kept, because they hold something linuxroot did not unpack: %s\n", kept);
    if (foreign[0]) printf("linuxroot: the manifest lists accounts linuxroot never adds (root, the people, TouhouOS's groups): they stay: %s\n", foreign);
    printf("linuxroot: the Linux distribution is gone; Linux programs that use shared libraries need one again (linuxroot FILE.tar)\n");
    return 0;
}

static int status(void) {
    Manifest mf;
    if (read_manifest(&mf) == 0) {
        unsigned long files = 0, dirs = 0;
        for (int i = 0; i < mf.n; i++) { if (mf.paths[i][0] == 'd') dirs++; else files++; }
        char when[40] = "?";
        time_t t = (time_t)mf.when;
        struct tm tm;
        if (mf.when && gmtime_r(&t, &tm)) strftime(when, sizeof when, "%Y-%m-%d %H:%M UTC", &tm);
        if (!mf.done) {
            printf("a Linux distribution was being unpacked into / from %s (%s) and did not finish: %lu files and links, %lu directories are there; linuxroot -d removes them\n",
                   mf.archive, when, files, dirs);
            return 0;
        }
        printf("a Linux distribution is installed in / from %s (%s)%s: %lu files and links, %lu directories, %d users and %d groups added (manifest %s); linuxroot -d removes "
               "it\n", mf.archive, when, g_on_volume ? " on the OUTSIDEWORLD volume" : "", files, dirs, mf.users.n, mf.groups.n, MANIFEST);
        return 0;
    }
    if (errno == EINVAL) { printf("%s is not a manifest of linuxroot\n", MANIFEST); return 1; }
    if (root_mounted()) { printf("a Linux root is mounted on " LINUX_ROOT " (a volume; no distribution is installed in /)\n"); return 0; }
    printf("no Linux root: no distribution is installed in / (linuxroot FILE.tar installs one)\n");
    return 1;
}

APPLET(linuxroot) {
    find_volume();
    if (argc == 1) return status();
    if (geteuid() != 0) { kb_error("only root may install or remove a Linux distribution (try: sudo linuxroot ...)"); return 1; }
    if (!strcmp(argv[1], "-d")) {
        if (argc != 2) { kb_error("usage: linuxroot FILE.tar[.gz] | linuxroot -d | linuxroot"); return 2; }
        return uninstall();
    }
    if (argc != 2 || argv[1][0] == '-') { kb_error("usage: linuxroot FILE.tar[.gz] | linuxroot -d | linuxroot"); return 2; }
    const char *archive = argv[1];
    if (root_mounted()) { kb_error(LINUX_ROOT " already holds a Linux root (umount " LINUX_ROOT " first: a distribution in / and one on " LINUX_ROOT " would be two)"); return 1; }
    if (access(MANIFEST, F_OK) == 0) {
        Manifest mf;
        if (read_manifest(&mf) == 0 && mf.done) kb_error("/ already holds a Linux distribution, from %s (linuxroot -d removes it first)", mf.archive);
        else kb_error("/ already holds a Linux distribution whose unpacking did not finish (linuxroot -d removes it first)");
        return 1;
    }
    if (access(archive, R_OK) < 0) { kb_error("%s: %s", archive, strerror(errno)); return 1; }
    return install(archive);
}
