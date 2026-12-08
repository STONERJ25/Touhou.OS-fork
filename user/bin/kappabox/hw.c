/* Hardware-facing tools: dd lsblk lspci lsusb. */
#include "kappabox.h"

static unsigned long long parse_size(const char *s) {
    char *end;
    unsigned long long v = strtoull(s, &end, 10);
    switch (*end) {
    case 'b': v *= 512; break;
    case 'k': case 'K': v *= 1024; break;
    case 'M': v *= 1024ull * 1024; break;
    case 'G': v *= 1024ull * 1024 * 1024; break;
    case 'w': v *= 2; break;
    }
    return v;
}

APPLET(dd) {
    const char *in = NULL, *out = NULL;
    unsigned long long bs = 512, count = ~0ull, skip = 0, seek = 0;
    int notrunc = 0, quiet = 0, sync_pad = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) { kb_error("unrecognized operand '%s'", argv[i]); return 1; }
        *eq = 0;
        const char *k = argv[i], *v = eq + 1;
        if (!strcmp(k, "if")) in = v;
        else if (!strcmp(k, "of")) out = v;
        else if (!strcmp(k, "bs") || !strcmp(k, "ibs") || !strcmp(k, "obs")) bs = parse_size(v);
        else if (!strcmp(k, "count")) count = strtoull(v, NULL, 10);
        else if (!strcmp(k, "skip")) skip = parse_size(v);
        else if (!strcmp(k, "seek")) seek = parse_size(v);
        else if (!strcmp(k, "status")) quiet = !strcmp(v, "none");
        else if (!strcmp(k, "conv")) { if (strstr(v, "notrunc")) notrunc = 1; if (strstr(v, "sync")) sync_pad = 1; }
        else { kb_error("unrecognized operand '%s=%s'", k, v); return 1; }
    }
    if (!bs) bs = 512;
    int ifd = in ? open(in, O_RDONLY) : 0;
    if (ifd < 0) { kb_error("failed to open '%s': %s", in, strerror(errno)); return 1; }
    int ofd = 1;
    if (out) {
        ofd = open(out, O_WRONLY | O_CREAT | (notrunc || seek ? 0 : O_TRUNC), 0644);
        if (ofd < 0) { kb_error("failed to open '%s': %s", out, strerror(errno)); return 1; }
    }
    char *buf = malloc((size_t)bs);
    if (!buf) kb_die("out of memory");
    if (skip) {
        if (lseek(ifd, (off_t)(skip * bs), SEEK_SET) < 0) {
            for (unsigned long long i = 0; i < skip; i++) if (read(ifd, buf, (size_t)bs) <= 0) break;
        }
    }
    if (seek) lseek(ofd, (off_t)(seek * bs), SEEK_SET);
    unsigned long long full_in = 0, part_in = 0, full_out = 0, part_out = 0, bytes = 0;
    long t0 = gap_time_ms();
    while (count--) {
        ssize_t n = read(ifd, buf, (size_t)bs);
        if (n < 0) { kb_error("error reading '%s': %s", in ? in : "stdin", strerror(errno)); break; }
        if (n == 0) break;
        if ((unsigned long long)n == bs) full_in++; else part_in++;
        size_t put = (size_t)n;
        if (sync_pad && (unsigned long long)n < bs) { memset(buf + n, 0, (size_t)bs - (size_t)n); put = (size_t)bs; }
        ssize_t off = 0;
        while ((size_t)off < put) {
            ssize_t w = write(ofd, buf + off, put - (size_t)off);
            if (w < 0) { kb_error("error writing '%s': %s", out ? out : "stdout", strerror(errno)); goto done; }
            off += w;
        }
        if (put == bs) full_out++; else part_out++;
        bytes += put;
    }
done:
    sync();
    if (!quiet) {
        long ms = gap_time_ms() - t0;
        if (ms < 1) ms = 1;
        fprintf(stderr, "%llu+%llu records in\n%llu+%llu records out\n%llu bytes copied, %.2f s, %.1f MB/s\n", full_in, part_in, full_out, part_out,
                bytes, (double)ms / 1000.0, (double)bytes / 1048576.0 / ((double)ms / 1000.0));
    }
    free(buf);
    return 0;
}

APPLET(lsblk) {
    FILE *f = fopen("/proc/partitions", "r");
    if (!f) { kb_error("/proc/partitions: %s", strerror(errno)); return 1; }
    /* /proc/blkfs names the filesystem that the kernel found on a device ("vdb1 ext4 rootfs": the label is the rest of the line); it is a file of its own so that the columns of
     * /proc/partitions, which several programs parse, stay as they were */
    struct { char name[32], fs[8], label[24]; } fsr[32];
    int nfs = 0;
    FILE *bf = fopen("/proc/blkfs", "r");
    if (bf) {
        char bl[128];
        while (nfs < 32 && fgets(bl, sizeof bl, bf)) {
            char lab[64] = "";
            if (sscanf(bl, "%31s %7s %63[^\n]", fsr[nfs].name, fsr[nfs].fs, lab) < 2) continue;
            strlcpy(fsr[nfs].label, strcmp(lab, "-") ? lab : "", sizeof fsr[nfs].label);
            nfs++;
        }
        fclose(bf);
    }
    char line[256];
    int any = 0;
    while (fgets(line, sizeof line, f)) {
        char name[32], parent[32], label[48], driver[24], model[64] = "";
        unsigned long long size, start;
        unsigned ss;
        int ro;
        if (sscanf(line, "%31s %llu %u %d %31s %llu %47s %23s %63[^\n]", name, &size, &ss, &ro, parent, &start, label, driver, model) < 8) continue;
        if (!any) { printf("%-12s %9s %-3s %-8s %-6s %-16s %-10s %s\n", "NAME", "SIZE", "RO", "TYPE", "FSTYPE", "LABEL", "DRIVER", "MODEL"); any = 1; }
        char sz[16];
        kb_format_size(size, sz, sizeof sz);
        const char *fst = "", *flabel = "";
        for (int i = 0; i < nfs; i++) if (!strcmp(fsr[i].name, name)) { fst = fsr[i].fs; flabel = fsr[i].label; }
        printf("%-12s %9s %-3d %-8s %-6s %-16s %-10s %s\n", name, sz, ro, strcmp(parent, "-") ? "part" : "disk", fst, strcmp(label, "-") ? label : flabel, driver,
               strcmp(model, "-") ? model : "");
    }
    fclose(f);
    if (!any) puts("no block devices");
    return 0;
}

/* The capability lines of one function from /proc/pcicaps (the kernel reads them from configuration space: kernel/arch/x86_64/hwinfo.c): the lines with
 * one leading tab after the function's own line, and with -vv the two-tab detail lines too. */
static void lspci_caps(const char *caps, const char *bdf, int verbose) {
    if (!caps) return;
    size_t bl = strlen(bdf);
    for (const char *p = caps; *p;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > bl && !strncmp(p, bdf, bl) && p[bl] == ':') {
            for (const char *q = e ? e + 1 : p + len; *q == '\t';) {
                const char *qe = strchr(q, '\n');
                size_t ql = qe ? (size_t)(qe - q) : strlen(q);
                if (verbose >= 2 || q[1] != '\t') printf("%.*s\n", (int)ql, q);
                q = qe ? qe + 1 : q + ql;
            }
            return;
        }
        p = e ? e + 1 : p + len;
    }
}

static char *lspci_slurp(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t cap = 4096, n = 0;
    char *b = malloc(cap);
    for (size_t got; b && (got = fread(b + n, 1, cap - n - 1, f)) > 0;) {
        n += got;
        if (n + 1 == cap) { char *nb = realloc(b, cap *= 2); if (!nb) { free(b); b = NULL; } else b = nb; }
    }
    fclose(f);
    if (b) b[n] = 0;
    return b;
}

/* lspci [-v | -vv]: the functions of /proc/pci; -v adds their BARs and the capability list (MSI with its vector count, 64-bit and per-vector masking bits,
 * MSI-X with its table size, PCI Express with the port type, power management), -vv the details of each capability. */
APPLET(lspci) {
    int verbose = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = verbose > 1 ? verbose : 1;
        else if (!strcmp(argv[i], "-vv") || !strcmp(argv[i], "-vvv")) verbose = 2;
        else { kb_error("usage: lspci [-v | -vv]"); return 2; }
    }
    FILE *f = fopen("/proc/pci", "r");
    if (!f) { kb_error("/proc/pci: %s", strerror(errno)); return 1; }
    char *caps = verbose ? lspci_slurp("/proc/pcicaps") : NULL;
    char line[256], cur[16] = "";
    while (fgets(line, sizeof line, f)) {
        if (isxdigit((unsigned char)line[0])) {
            if (cur[0]) lspci_caps(caps, cur, verbose);
            sscanf(line, "%15s", cur);
            fputs(line, stdout);
        } else if (verbose) {
            fputs(line, stdout);
        }
    }
    if (cur[0]) lspci_caps(caps, cur, verbose);
    fclose(f);
    free(caps);
    return 0;
}

APPLET(lsusb) {
    FILE *f = fopen("/proc/usb", "r");
    if (!f) { puts("no USB subsystem (no /proc/usb)"); return 1; }
    char line[256];
    while (fgets(line, sizeof line, f)) fputs(line, stdout);
    fclose(f);
    return 0;
}
