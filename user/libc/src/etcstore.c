/*
 * Keine's records: /etc files kept on the HUMANVILLAGE volume so they survive a restart. See etcstore.h and
 * docs/PERSISTENT_ETC.md for the design (where the files live, the boot order, atomic writes, how shadow stays root's).
 */
#include <etcstore.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <arpa/inet.h>
#include <abi.h>

const char *const etc_kept_names[] = { "passwd", "shadow", "group", "hostname", "timezone", "network.conf", "update.conf", NULL };

/* Where each kept file lives while the system runs (docs/UNIFIED_ROOT.md, phase 1A): the files every program shares stay in /etc,
 * TouhouOS's own settings are in /Hakurei/etc, where no distribution writes. The volume keeps all seven side by side under their
 * names, as before the move, so a copy kept by an older system is found and put back at its new home. */
static const char *const etc_live_paths[] = { "/etc/passwd", "/etc/shadow", "/etc/group", "/etc/hostname",
                                              "/Hakurei/etc/timezone", "/Hakurei/etc/network.conf", "/Hakurei/etc/update.conf", NULL };

const char *etc_live_path(const char *name) {
    for (int i = 0; etc_kept_names[i]; i++) if (!strcmp(name, etc_kept_names[i])) return etc_live_paths[i];
    return NULL;
}

static char g_note[160];

const char *etc_note(void) { return g_note; }

static void note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_note, sizeof g_note, fmt, ap);
    va_end(ap);
}

int etc_is_kept(const char *name) {
    for (int i = 0; etc_kept_names[i]; i++) if (!strcmp(name, etc_kept_names[i])) return 1;
    return 0;
}

unsigned etc_file_mode(const char *name) { return strcmp(name, "shadow") ? 0644 : 0600; }

/* ------------------------------------------------------------------------------------------------ checking */

typedef struct { char *why; size_t n; } Why;

static int bad(Why *w, int line, const char *fmt, ...) {
    char msg[120];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (w->why && w->n) {
        if (line > 0) snprintf(w->why, w->n, "line %d: %s", line, msg);
        else snprintf(w->why, w->n, "%s", msg);
    }
    return -1;
}

/* Splits a line (no newline) at `sep` into at most `max` fields; returns how many there are (more than max: max + 1). */
static int split(char *line, char sep, char **f, int max) {
    int n = 0;
    char *p = line;
    for (;;) {
        if (n == max) return max + 1;
        f[n++] = p;
        char *c = strchr(p, sep);
        if (!c) return n;
        *c = 0;
        p = c + 1;
    }
}

static int count_fields(const char *line, char sep) {
    int n = 1;
    for (; *line; line++) n += *line == sep;
    return n;
}

static bool good_name(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 31 || s[0] == '-' || s[0] == '.') return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) return false;
    return true;
}

static bool good_number(const char *s, unsigned long max) {
    if (!*s || strlen(s) > 10) return false;
    unsigned long v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (unsigned long)(*p - '0');
    }
    return v <= max;
}

static bool is_hex(const char *s, size_t n) {
    if (strlen(s) != n) return false;
    for (size_t i = 0; i < n; i++) if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return true;
}

/* A name that appears twice is a damaged file, not a choice. Names are kept in a small list while checking. */
typedef struct { char names[256][32]; int n; } Seen;

static bool seen_before(Seen *s, const char *name) {
    for (int i = 0; i < s->n; i++) if (!strcmp(s->names[i], name)) return true;
    if (s->n < 256) snprintf(s->names[s->n++], sizeof s->names[0], "%s", name);
    return false;
}

static int check_passwd(char *line, int ln, Why *w, Seen *seen, bool *root) {
    char *f[8];
    int fields = count_fields(line, ':');
    if (fields != 7) return bad(w, ln, "%d fields, a passwd line has 7", fields);
    split(line, ':', f, 7);
    if (!good_name(f[0])) return bad(w, ln, "'%s' is not a user name", f[0]);
    if (!good_number(f[2], 4294967294ul)) return bad(w, ln, "the uid of %s is not a number", f[0]);
    if (!good_number(f[3], 4294967294ul)) return bad(w, ln, "the gid of %s is not a number", f[0]);
    if (f[5][0] != '/') return bad(w, ln, "the home of %s is not an absolute path", f[0]);
    if (f[6][0] != '/') return bad(w, ln, "the shell of %s is not an absolute path", f[0]);
    if (seen_before(seen, f[0])) return bad(w, ln, "%s is listed twice", f[0]);
    if (!strcmp(f[0], "root") && !strcmp(f[2], "0")) *root = true;
    return 0;
}

static int check_group(char *line, int ln, Why *w, Seen *seen) {
    char *f[5];
    int fields = count_fields(line, ':');
    if (fields != 4) return bad(w, ln, "%d fields, a group line has 4", fields);
    split(line, ':', f, 4);
    if (!good_name(f[0])) return bad(w, ln, "'%s' is not a group name", f[0]);
    if (!good_number(f[2], 4294967294ul)) return bad(w, ln, "the gid of %s is not a number", f[0]);
    if (f[3][0]) {
        char *m[300];
        int k = split(f[3], ',', m, 299);
        for (int i = 0; i < k && i < 299; i++) if (!good_name(m[i])) return bad(w, ln, "'%s' in group %s is not a user name", m[i], f[0]);
    }
    if (seen_before(seen, f[0])) return bad(w, ln, "group %s is listed twice", f[0]);
    return 0;
}

/* The characters of crypt(3)'s base-64 alphabet, and those plus the '$', '=' and ',' of a setting ("rounds=5000$salt") between p and end. */
static bool crypt_chars(const char *p) {
    for (; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '/')) return false;
    return true;
}

static bool crypt_chars_or_param(const char *p, const char *end) {
    for (; p < end; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '/' || *p == '$' || *p == '=' || *p == ','))
            return false;
    return true;
}

static int check_shadow(char *line, int ln, Why *w, Seen *seen, bool *root) {
    char *f[10];
    int fields = count_fields(line, ':');
    if (fields < 2 || fields > 9) return bad(w, ln, "%d fields, a shadow line has 2 to 9", fields);
    split(line, ':', f, 9);
    if (!good_name(f[0])) return bad(w, ln, "'%s' is not a user name", f[0]);
    const char *h = f[1];
    if (!strncmp(h, "$gap$", 5)) {
        const char *salt = h + 5, *d = strchr(salt, '$');
        if (!d || d == salt || d - salt > 22 || !is_hex(d + 1, 64)) return bad(w, ln, "the password hash of %s is damaged", f[0]);
    } else if (h[0] == '$' && (h[1] == '6' || h[1] == '5') && h[2] == '$') {          /* SHA-crypt, what TouhouOS writes since 2026-12-08 (crypto.c) */
        const char *last = strrchr(h, '$');
        size_t want = h[1] == '6' ? 86 : 43;
        if (last - h < 4 || strlen(last + 1) != want || !crypt_chars(last + 1) || !crypt_chars_or_param(h + 3, last))
            return bad(w, ln, "the password hash of %s is damaged", f[0]);
    } else if (h[0] == '$') {                           /* another scheme of crypt(3) ($y$ yescrypt, $1$ ...): a valid line, which TouhouOS's own tools cannot check */
        if (!crypt_chars_or_param(h, h + strlen(h))) return bad(w, ln, "the password hash of %s is damaged", f[0]);
    } else if (h[0] && h[0] != '!' && h[0] != '*') {
        return bad(w, ln, "the password field of %s is neither a crypt hash ($6$ ...), a $gap$ hash, empty, '!' nor '*'", f[0]);
    }
    if (seen_before(seen, f[0])) return bad(w, ln, "%s is listed twice", f[0]);
    if (!strcmp(f[0], "root")) *root = true;
    return 0;
}

static bool parse_ipv4(const char *s, unsigned long *out) {
    unsigned long v = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return false;
        unsigned long o = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') { o = o * 10 + (unsigned long)(*s++ - '0'); if (++digits > 3) return false; }
        if (o > 255) return false;
        v = v << 8 | o;
        if (part < 3 && *s++ != '.') return false;
    }
    if (*s) return false;
    *out = v;
    return true;
}

static bool usable_host(unsigned long a) {
    unsigned top = (unsigned)(a >> 24);
    return top != 0 && top != 127 && top < 224;
}

static bool good_mac(const char *s) {
    if (strlen(s) != 17) return false;
    for (int i = 0; i < 17; i++) {
        char c = s[i];
        if (i % 3 == 2) { if (c != ':') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

/* An IPv6 address that a line of network.conf may give a card: not ::, not ::1, not a multicast address, not v4-mapped, not link-local (the kernel makes the link-local one). */
static bool usable_host6(const unsigned char *a) {
    bool zero = true;
    for (int i = 0; i < 16; i++) if (a[i]) zero = false;
    if (zero) return false;
    if (a[0] == 0xFF) return false;
    if (a[0] == 0xFE && (a[1] & 0xC0) == 0x80) return false;
    bool lead0 = true;
    for (int i = 0; i < 10; i++) if (a[i]) lead0 = false;
    if (lead0 && ((a[10] == 0xFF && a[11] == 0xFF) || (a[10] == 0 && a[11] == 0 && a[12] == 0 && a[13] == 0 && a[14] == 0 && a[15] == 1))) return false;
    return true;
}

/* network.conf: IFACE dhcp|static ADDR/PREFIX [gateway GW] [dns D [D [D]]] [mac XX:XX:XX:XX:XX:XX]   and   IFACE static6 ADDR/PREFIX [gateway GW] [mac XX:XX:XX:XX:XX:XX] (IPv6, beside the other line of the card) */
static int check_network(char *line, int ln, Why *w, Seen *seen) {
    char *t[16];
    int n = 0;
    for (char *p = strtok(line, " \t"); p; p = strtok(NULL, " \t")) {
        if (n == 16) return bad(w, ln, "too many words");
        t[n++] = p;
    }
    if (n < 2) return bad(w, ln, "expected 'IFACE dhcp' or 'IFACE static ADDR/PREFIX ...'");
    if (strlen(t[0]) > 15 || !good_name(t[0])) return bad(w, ln, "'%s' is not a card name", t[0]);
    int i = 2;
    unsigned long addr = 0, mask = 0, gw = 0;
    if (!strcmp(t[1], "static6")) {                                    /* an IPv6 address (and a default router), checked with duplicate address detection when it is applied */
        if (n < 3) return bad(w, ln, "static6 needs ADDR/PREFIX");
        char a[64];
        snprintf(a, sizeof a, "%s", t[2]);
        char *slash = strchr(a, '/');
        if (!slash) return bad(w, ln, "'%s' has no /PREFIX", t[2]);
        *slash = 0;
        unsigned char ad[16], gb[16];
        if (inet_pton(AF_INET6, a, ad) != 1 || !usable_host6(ad)) return bad(w, ln, "'%s' is not a usable IPv6 address", a);
        if (!good_number(slash + 1, 128) || atoi(slash + 1) < 1) return bad(w, ln, "the prefix must be 1 to 128");
        int plen = atoi(slash + 1);
        const char *mac6 = "";
        for (i = 3; i < n;) {
            if (!strcmp(t[i], "gateway") && i + 1 < n) {
                bool ll = false, inside = true;
                if (inet_pton(AF_INET6, t[i + 1], gb) != 1 || !usable_host6(gb)) {
                    ll = inet_pton(AF_INET6, t[i + 1], gb) == 1 && gb[0] == 0xFE && (gb[1] & 0xC0) == 0x80;     /* a router is usually named by its link-local address */
                    if (!ll) return bad(w, ln, "the gateway %s is not an IPv6 address", t[i + 1]);
                }
                for (int b = 0; b < 16 && b * 8 < plen; b++) {
                    unsigned char m = plen - b * 8 >= 8 ? 0xFF : (unsigned char)(0xFF << (8 - (plen - b * 8)));
                    if ((gb[b] ^ ad[b]) & m) inside = false;
                }
                if (!ll && !inside) return bad(w, ln, "the gateway %s is neither link-local nor inside the card's prefix", t[i + 1]);
                if (!memcmp(gb, ad, 16)) return bad(w, ln, "the gateway is the card's own address");
                i += 2;
            } else if (!strcmp(t[i], "mac") && i + 1 < n) {
                if (!good_mac(t[i + 1])) return bad(w, ln, "'%s' is not a MAC address", t[i + 1]);
                mac6 = t[i + 1];
                i += 2;
            } else {
                return bad(w, ln, "unexpected '%s'", t[i]);
            }
        }
        char key6[56];
        snprintf(key6, sizeof key6, "%s/6/%s", t[0], mac6);
        if (seen_before(seen, key6)) return bad(w, ln, "%s%s%s has two static6 lines", t[0], mac6[0] ? " " : "", mac6);
        return 0;
    }
    bool is_static = !strcmp(t[1], "static"), have_gw = false;
    if (is_static) {
        if (n < 3) return bad(w, ln, "static needs ADDR/PREFIX");
        char a[24];
        snprintf(a, sizeof a, "%s", t[2]);
        char *slash = strchr(a, '/');
        if (!slash) return bad(w, ln, "'%s' has no /PREFIX", t[2]);
        *slash = 0;
        if (!parse_ipv4(a, &addr) || !usable_host(addr)) return bad(w, ln, "'%s' is not a usable address", a);
        if (!good_number(slash + 1, 30) || atoi(slash + 1) < 1) return bad(w, ln, "the prefix must be 1 to 30");
        mask = 0xFFFFFFFFul << (32 - atoi(slash + 1)) & 0xFFFFFFFFul;
        i = 3;
    } else if (strcmp(t[1], "dhcp")) {
        return bad(w, ln, "'%s' is neither dhcp, static nor static6", t[1]);
    }
    const char *mac = "";
    while (i < n) {
        if (!strcmp(t[i], "gateway") && is_static && i + 1 < n) {
            if (!parse_ipv4(t[i + 1], &gw) || !usable_host(gw) || gw == addr || (gw & mask) != (addr & mask))
                return bad(w, ln, "the gateway %s is not inside the card's network", t[i + 1]);
            have_gw = true;
            i += 2;
        } else if (!strcmp(t[i], "dns") && is_static && i + 1 < n) {
            int k = 0;
            unsigned long d;
            for (i++; i < n && parse_ipv4(t[i], &d); i++) if (++k > 3) return bad(w, ln, "at most three name servers");
            if (!k) return bad(w, ln, "dns needs an address");
        } else if (!strcmp(t[i], "mac") && i + 1 < n) {
            if (!good_mac(t[i + 1])) return bad(w, ln, "'%s' is not a MAC address", t[i + 1]);
            mac = t[i + 1];
            i += 2;
        } else {
            return bad(w, ln, "unexpected '%s'", t[i]);
        }
    }
    (void)have_gw;
    char key[48];
    snprintf(key, sizeof key, "%s/%s", t[0], mac);
    if (seen_before(seen, key)) return bad(w, ln, "%s%s%s is configured twice", t[0], mac[0] ? " " : "", mac);
    return 0;
}

/* update.conf: key=value; url= (http:// or https://) and key= (16 lower-case hex digits, or empty) are understood. */
static int check_update(char *line, int ln, Why *w, Seen *seen) {
    char *eq = strchr(line, '=');
    if (!eq || eq == line) return bad(w, ln, "expected key=value");
    *eq = 0;
    const char *k = line, *v = eq + 1;
    for (const char *p = k; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) return bad(w, ln, "'%s' is not a key", k);
    if (seen_before(seen, k)) return bad(w, ln, "%s is set twice", k);
    if (!strcmp(k, "url")) {
        if (v[0] && strncmp(v, "http://", 7) && strncmp(v, "https://", 8)) return bad(w, ln, "the url must start with http:// or https://");
        if (strlen(v) > 200) return bad(w, ln, "the url is longer than 200 characters");
        for (const char *p = v; *p; p++) if (*p == ' ' || *p == '\t') return bad(w, ln, "the url contains a space");
    } else if (!strcmp(k, "key")) {
        if (v[0] && !is_hex(v, 16)) return bad(w, ln, "the key id must be 16 lower-case hex digits");
    }
    return 0;
}

static int check_oneline(const char *name, char *line, int ln, Why *w, int *count) {
    if (++*count > 1) return bad(w, ln, "%s holds a single line", name);
    size_t n = strlen(line);
    if (!strcmp(name, "hostname")) {
        if (n > 31) return bad(w, ln, "a host name has at most 31 characters");
        if (line[0] == '-' || line[n - 1] == '-') return bad(w, ln, "a host name does not start or end with '-'");
        for (const char *p = line; *p; p++)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-'))
                return bad(w, ln, "a host name has only letters, digits and '-'");
    } else {
        if (n > 63) return bad(w, ln, "a time zone has at most 63 characters");
        if (!((line[0] >= 'A' && line[0] <= 'Z') || (line[0] >= 'a' && line[0] <= 'z') || line[0] == '<'))
            return bad(w, ln, "a time zone starts with its name (UTC, JST-9, EST5EDT,M3.2.0,M11.1.0)");
        for (const char *p = line; *p; p++) if (*p == ' ' || *p == '\t') return bad(w, ln, "a time zone has no spaces");
    }
    return 0;
}

int etc_validate(const char *name, const char *data, size_t len, char *why, size_t whylen) {
    Why w = { why, whylen };
    if (why && whylen) why[0] = 0;
    if (!etc_is_kept(name)) return bad(&w, 0, "%s is not one of the kept files", name);
    if (len > ETC_MAX_BYTES) return bad(&w, 0, "%lu bytes, more than %d", (unsigned long)len, ETC_MAX_BYTES);
    bool conf = !strcmp(name, "network.conf") || !strcmp(name, "update.conf");
    if (len == 0) return conf ? 0 : bad(&w, 0, "the file is empty");
    if (data[len - 1] != '\n') return bad(&w, 0, "the last line is cut short, it has no newline");
    int ln = 1;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        if (c == '\n') { ln++; continue; }
        if (c == 0) return bad(&w, ln, "a NUL byte");
        if ((c < 0x20 && c != '\t') || c == 0x7F) return bad(&w, ln, "a control character (0x%02x)", c);
    }
    char *copy = malloc(len + 1);
    if (!copy) return bad(&w, 0, "out of memory");
    memcpy(copy, data, len);
    copy[len] = 0;
    Seen *seen = calloc(1, sizeof *seen);
    if (!seen) { free(copy); return bad(&w, 0, "out of memory"); }
    bool root = false;
    int rc = 0, count = 0;
    ln = 0;
    for (char *p = copy, *nl; rc == 0 && *p; p = nl + 1) {
        nl = strchr(p, '\n');
        *nl = 0;
        ln++;
        if (!*p) continue;                                           /* blank lines are allowed everywhere */
        if (conf && p[0] == '#') continue;
        if (!strcmp(name, "passwd")) rc = check_passwd(p, ln, &w, seen, &root);
        else if (!strcmp(name, "group")) rc = check_group(p, ln, &w, seen);
        else if (!strcmp(name, "shadow")) rc = check_shadow(p, ln, &w, seen, &root);
        else if (!strcmp(name, "network.conf")) rc = check_network(p, ln, &w, seen);
        else if (!strcmp(name, "update.conf")) rc = check_update(p, ln, &w, seen);
        else rc = check_oneline(name, p, ln, &w, &count);
    }
    if (rc == 0) {
        if ((!strcmp(name, "passwd") || !strcmp(name, "shadow")) && !root) rc = bad(&w, 0, "there is no line for root");
        else if ((!strcmp(name, "hostname") || !strcmp(name, "timezone")) && count == 0) rc = bad(&w, 0, "the file has no %s in it", name);
        else if (!strcmp(name, "group") && seen->n == 0) rc = bad(&w, 0, "there are no groups in it");
    }
    free(seen);
    free(copy);
    return rc;
}

/* ------------------------------------------------------------------------------------------------ the move of the programs */

/* Before phase 1A of docs/UNIFIED_ROOT.md TouhouOS's programs were in /bin and /sbin, so such a system names its shells there: /bin/gapsh.
 * Since 1A they are in /ScarletDevilMansion/bin and /sbin, and /bin (a link to usr/bin) belongs to a distribution: /bin/bash is a real
 * shell once one is installed, and /bin/sh is TouhouOS's fallback or the distribution's dash. Both spellings meet in one rule, which
 * the lead decided on 2026-12-01 (docs/reviews/2026-12-01-unify.md, F3 and F4):
 *   in RAM (etc_migrate, at boot)   /bin/NAME and /sbin/NAME are read as /ScarletDevilMansion/bin/NAME (sbin/NAME) when that name does not
 *                                   exist and TouhouOS's does: /bin/gapsh is TouhouOS's shell; /bin/bash and /bin/sh stay as written;
 *   on the volume (keep_on_volume)  TouhouOS's own shells are kept in the old spelling, /ScarletDevilMansion/bin/NAME as /bin/NAME when
 *                                   /bin/NAME does not exist: a build from before 1A that an update is rolled back to finds them, and
 *                                   the rule above reads them back exactly. A shell whose /bin/NAME exists as well
 *                                   (/ScarletDevilMansion/bin/sh: /bin/sh is the fallback) is kept as it is.
 * Every other byte stays as it was. */
static const char SDM[] = "/ScarletDevilMansion";

/* For a shell SH (SL bytes): the length of its "/bin/" or "/sbin/" part, when it is one of those directories and one name without a
 * slash after it; 0 otherwise. */
static size_t old_dir(const char *sh, size_t sl) {
    size_t d = sl > 5 && !memcmp(sh, "/bin/", 5) ? 5 : sl > 6 && !memcmp(sh, "/sbin/", 6) ? 6 : 0;
    return d && !memchr(sh + d, '/', sl - d) && sl < 200 ? d : 0;
}

static bool exists(const char *a, size_t al, const char *b, size_t bl) {
    char p[256];
    if (al + bl >= sizeof p) return false;
    memcpy(p, a, al);
    memcpy(p + al, b, bl);
    p[al + bl] = 0;
    return access(p, F_OK) == 0;
}

/* Rewrites the shells of a passwd text: to_new (RAM) /bin/NAME -> SDM/bin/NAME, or the reverse (the volume). The number of shells
 * rewritten (0: *data untouched), -1 with errno. */
static int respell(char **data, size_t *len, bool to_new) {
    const char *in = *data;
    size_t n = *len, lines = 1;
    for (size_t i = 0; i < n; i++) lines += in[i] == '\n';
    char *out = malloc(n + lines * (sizeof SDM) + 1);               /* a rewrite adds at most 20 bytes to a line */
    if (!out) return -1;
    size_t o = 0;
    int moved = 0;
    for (size_t i = 0; i < n;) {
        const char *line = in + i, *nl = memchr(line, '\n', n - i);
        size_t ll = nl ? (size_t)(nl - line) : n - i, at = ll;
        for (size_t k = 0, colons = 0; k < ll; k++) if (line[k] == ':' && ++colons == 6) { at = k + 1; break; }   /* the shell: after the sixth ':' */
        const char *sh = line + at;
        size_t sl = ll - at, d;
        memcpy(out + o, line, at);
        o += at;
        if (to_new && (d = old_dir(sh, sl)) && !exists(sh, sl, "", 0) && exists(SDM, sizeof SDM - 1, sh, sl)) {
            memcpy(out + o, SDM, sizeof SDM - 1);                   /* /bin/gapsh -> /ScarletDevilMansion/bin/gapsh */
            o += sizeof SDM - 1;
            moved++;
        } else if (!to_new && sl > sizeof SDM - 1 && !memcmp(sh, SDM, sizeof SDM - 1) && old_dir(sh + sizeof SDM - 1, sl - (sizeof SDM - 1)) &&
                   !exists(sh + sizeof SDM - 1, sl - (sizeof SDM - 1), "", 0)) {
            sh += sizeof SDM - 1;                                   /* /ScarletDevilMansion/bin/gapsh -> /bin/gapsh */
            sl -= sizeof SDM - 1;
            moved++;
        }
        memcpy(out + o, sh, sl);
        o += sl;
        if (nl) out[o++] = '\n';
        i += ll + (nl ? 1 : 0);
    }
    if (!moved) { free(out); return 0; }
    if (o > ETC_MAX_BYTES) { free(out); errno = EFBIG; return -1; }
    out[o] = 0;
    free(*data);
    *data = out;
    *len = o;
    return moved;
}

int etc_migrate(const char *name, char **data, size_t *len) {
    return strcmp(name, "passwd") ? 0 : respell(data, len, true);
}

/* ------------------------------------------------------------------------------------------------ writing */

int etc_volume_present(int *ro) {
    struct statfs st;
    if (ro) *ro = 0;
    if (statfs("/HumanVillage", &st) < 0 || strcmp(st.f_mntonname, "/HumanVillage")) return 0;
    if (ro) *ro = (st.f_flags & MNT_RDONLY) != 0;
    return 1;
}

int etc_write_atomic(const char *path, const void *data, size_t len, unsigned mode, int durable) {
    char tmp[256];
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) { errno = ENAMETOOLONG; return -1; }
    /* NAME.new is made new, never opened as it is: a symbolic link there (an archive's etc/passwd.new, docs/reviews/2026-12-01-unify.md
     * F1) would have this write, chmod and rename go through it as root. What is there goes first (a file a power cut left behind); a
     * directory there cannot go, and the write is refused (F6). */
    struct stat st;
    if (lstat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) { errno = EISDIR; return -1; }
    if (unlink(tmp) < 0 && errno != ENOENT) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);   /* born with the final mode: shadow is never readable */
    if (fd < 0) return -1;
    const char *p = data;
    size_t left = len;
    while (left) {
        ssize_t n = write(fd, p, left);
        if (n <= 0) { int e = n < 0 ? errno : EIO; close(fd); unlink(tmp); errno = e; return -1; }
        p += n;
        left -= (size_t)n;
    }
    if (close(fd) < 0) { int e = errno; unlink(tmp); errno = e; return -1; }
    if (!durable) chmod(tmp, mode);                                  /* tmpfs: exactly MODE whatever the umask; FAT decides by itself */
    if (durable) sync();                                             /* the new contents reach the disk before the name moves */
    if (rename(tmp, path) < 0) { int e = errno; unlink(tmp); errno = e; return -1; }
    if (durable) sync();
    return 0;
}

static char *read_small(const char *path, size_t *len);

/* Accounts in RAM only (etcstore.h; the lead's rule of 2026-12-01, which replaced matching linuxroot's manifest by name): the volume keeps
 * root and the people, whatever wrote the live file. A user is kept when it is root (uid 0 by that name) or its uid is in the people's
 * range; a group when it is root's, in that range, or TouhouOS's seat group shrine (gid 100: the people's desktop seats). Every other
 * account (a distribution's system accounts that linuxroot merged, the ones a package's useradd adds, nobody and nogroup) lives in RAM
 * only. A line whose id cannot be read is kept as it is (etc_validate refuses such a text anyway). */
static bool kept_id(const char *line, size_t nlen, unsigned long id, bool group) {
    if (id == 0) return nlen == 4 && !memcmp(line, "root", 4);
    if (id >= ETC_KEPT_ID_MIN && id <= ETC_KEPT_ID_MAX) return true;
    return group && nlen == 6 && !memcmp(line, "shrine", 6);
}

/* The id (third field) of a passwd or group line of LL bytes; false when it has none. */
static bool line_id(const char *line, size_t ll, unsigned long *id) {
    const char *c1 = memchr(line, ':', ll), *c2 = c1 ? memchr(c1 + 1, ':', ll - (size_t)(c1 - line) - 1) : NULL;
    if (!c2) return false;
    char *end;
    *id = strtoul(c2 + 1, &end, 10);
    return end != c2 + 1 && *end == ':';
}

/* The members field of a group line of LL bytes (after its third colon), or NULL. */
static const char *group_members(const char *line, size_t ll) {
    const char *c = line, *end = line + ll;
    for (int k = 0; k < 3; k++) {
        c = memchr(c, ':', (size_t)(end - c));
        if (!c) return NULL;
        c++;
    }
    return c;
}

/* "\nNAME\n" for every account of TouhouOS's own: the users of PWTEXT whose uid kept_id keeps (root, the people), and the names and members of the group lines
 * of TEXT (O bytes) whose gid it keeps (root's, the people's own groups, shrine: every resident has a group of her name). A malloc'd text, or NULL. */
static char *touhou_names(const char *pwtext, const char *text, size_t o) {
    size_t pl = pwtext ? strlen(pwtext) : 0, n = 1;
    char *names = malloc(2 * (pl + o) + 4);                             /* (every name and member with its newline: at most twice the texts) */
    if (!names) return NULL;
    names[0] = '\n';
    for (int src = 0; src < 2; src++) {
        const char *t = src ? text : pwtext;
        size_t len = src ? o : pl;
        for (size_t i = 0; t && i < len;) {
            const char *line = t + i, *nl = memchr(line, '\n', len - i);
            size_t ll = nl ? (size_t)(nl - line) : len - i;
            const char *c1 = memchr(line, ':', ll), *m = src ? group_members(line, ll) : NULL;
            unsigned long id;
            if (c1 && line_id(line, ll, &id) && kept_id(line, (size_t)(c1 - line), id, src == 1)) {
                memcpy(names + n, line, (size_t)(c1 - line));
                n += (size_t)(c1 - line);
                names[n++] = '\n';
                for (const char *e = line + ll; m && m < e;) {                  /* the members, one per line */
                    const char *comma = memchr(m, ',', (size_t)(e - m)), *stop = comma ? comma : e;
                    if (stop > m) { memcpy(names + n, m, (size_t)(stop - m)); n += (size_t)(stop - m); names[n++] = '\n'; }
                    m = stop + 1;
                }
            }
            i += ll + (nl ? 1 : 0);
        }
    }
    names[n] = 0;
    return names;
}

/* The group lines of the volume name no account of TouhouOS's as a member (the lead, 2026-12-08, after F3 of docs/reviews/2026-12-08-phase4.md): the volume
 * makes no account with TouhouOS's ids, but `sudo:x:27:reimu` in its /etc/group put a resident in the distribution's group sudo, and with the distribution's
 * set-user-ID sudo honoured (docs/UNIFIED_ROOT.md, "State: Linux privileges") a volume changed offline handed her root that way; disk, shadow or adm give as
 * much by other roads, so every group of the volume is cleaned, not sudo alone. TEXT (O bytes) is the merged group text: a line whose gid kept_id does not
 * keep is the volume's, and its members that are TouhouOS's accounts (touhou_names) are left out. A resident joins a group of the distribution at run time
 * (root's `adduser reimu sudo`, or an edit of /etc/group): that lasts until the next start, whose merge takes the volume's line without her. Returns the new
 * length; *DROPPED counts the members left out, FIRST names the first of them. */
static size_t people_out_of_volume_groups(char *text, size_t o, const char *pwtext, int *dropped, char *first, size_t fcap) {
    char *names = touhou_names(pwtext, text, o), *res = names ? malloc(o + 1) : NULL;
    if (!res) { free(names); return o; }
    size_t w = 0;
    for (size_t i = 0; i < o;) {
        const char *line = text + i, *nl = memchr(line, '\n', o - i);
        size_t ll = nl ? (size_t)(nl - line) : o - i;
        const char *c1 = memchr(line, ':', ll), *m = group_members(line, ll), *e = line + ll;
        unsigned long gid;
        if (!c1 || !m || !line_id(line, ll, &gid) || kept_id(line, (size_t)(c1 - line), gid, true)) {
            memcpy(res + w, line, ll);                                    /* TouhouOS's own line, or one that is not of that shape: as it is */
            w += ll;
        } else {
            memcpy(res + w, line, (size_t)(m - line));
            w += (size_t)(m - line);
            bool any = false;
            while (m < e) {
                const char *comma = memchr(m, ',', (size_t)(e - m)), *stop = comma ? comma : e;
                char key[40];
                size_t ml = (size_t)(stop - m);
                bool ours = false;
                if (ml && ml < sizeof key - 2) {
                    key[0] = '\n';
                    memcpy(key + 1, m, ml);
                    key[ml + 1] = '\n';
                    key[ml + 2] = 0;
                    ours = strstr(names, key) != NULL;
                }
                if (ours) {
                    if (!(*dropped)++) snprintf(first, fcap, "%.*s in %.*s", (int)ml, m, (int)(c1 - line), line);
                } else if (ml) {
                    if (any) res[w++] = ',';
                    memcpy(res + w, m, ml);
                    w += ml;
                    any = true;
                }
                m = stop + 1;
            }
        }
        if (nl) res[w++] = '\n';
        i += ll + (nl ? 1 : 0);
    }
    memcpy(text, res, w);
    free(res);
    free(names);
    return w;
}

/* Is the live /etc/passwd's line for the user NAME (NLEN bytes) one the volume does not keep? A shadow line belongs to whoever the passwd
 * line of its name is (after `deluser --force games`, a distribution's, and `adduser games`, a resident, the name is a resident's:
 * docs/reviews/2026-12-01-unify.md, F15); a shadow line without a passwd line is kept (adduser writes shadow first). */
static bool passwd_in_ram(const char *pwtext, const char *name, size_t nlen) {
    for (const char *p = pwtext; p && *p;) {
        const char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        unsigned long id;
        if (ll > nlen && !strncmp(p, name, nlen) && p[nlen] == ':') return line_id(p, ll, &id) && !kept_id(p, nlen, id, false);
        p = nl ? nl + 1 : NULL;
    }
    return false;
}

/* DATA without the lines of the accounts in RAM only (kept_id; in shadow by the live passwd's line of the same name). Returns a malloc'd
 * copy (*olen bytes), or NULL when nothing is left out (or for the other files). */
static char *without_ram_accounts(const char *name, const char *data, size_t len, size_t *olen) {
    bool pw = !strcmp(name, "passwd"), gr = !strcmp(name, "group"), sh = !strcmp(name, "shadow");
    if (!pw && !gr && !sh) return NULL;
    size_t pwlen = 0;
    char *pwtext = sh ? read_small("/etc/passwd", &pwlen) : NULL;
    if (pwtext && pwlen > ETC_MAX_BYTES) { free(pwtext); pwtext = NULL; }       /* too long to be a passwd: every shadow line is kept */
    if (pwtext) pwtext[pwlen] = 0;                                   /* read_small's buffer holds ETC_MAX_BYTES + 1 */
    char *out = malloc(len + 1);
    size_t o = 0;
    bool dropped = false;
    for (size_t i = 0; out && i < len;) {
        const char *line = data + i, *nl = memchr(line, '\n', len - i);
        size_t ll = nl ? (size_t)(nl - line) + 1 : len - i;
        const char *c1 = memchr(line, ':', ll);
        size_t nlen = c1 ? (size_t)(c1 - line) : 0;
        unsigned long id;
        bool drop = c1 && (sh ? passwd_in_ram(pwtext, line, nlen) : line_id(line, ll, &id) && !kept_id(line, nlen, id, gr));
        if (drop) dropped = true;
        else { memcpy(out + o, line, ll); o += ll; }
        i += ll;
    }
    free(pwtext);
    if (!out || !dropped) { free(out); return NULL; }
    *olen = o;
    return out;
}

/* What the passwd text PW says of the user NAME (NLEN bytes): 0 no line, 1 root or one of the people, 2 any other account. */
static int passwd_kind(const char *pw, const char *name, size_t nlen) {
    for (const char *p = pw; p && *p;) {
        const char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        unsigned long id;
        if (ll > nlen && !strncmp(p, name, nlen) && p[nlen] == ':') return line_id(p, ll, &id) && kept_id(p, nlen, id, false) ? 1 : 2;
        p = nl ? nl + 1 : NULL;
    }
    return 0;
}

/* The ids TouhouOS gives a meaning to itself (docs/reviews/2026-12-08-phase4.md, F3): 0 (root, the root group), the people's range, and the shrine's group (gid
 * 100: the display and input devices, sys_reboot). An account of SYSTEM (the OUTSIDEWORLD volume's) that has one of them is never taken, whatever its name: kept_id
 * looks at the name for 0 and 100 (the people's own root and shrine lines), so `toor:x:0:0` was a second root with the volume's empty password, `wheel:x:0:reimu`
 * put a resident in root's group and `seat:x:100:daemon` gave an account of the volume the shrine's devices. A user's primary group counts as one of its ids. */
#define SHRINE_GID 100

static bool reserved_id(unsigned long id, bool group) {
    return id == 0 || (id >= ETC_KEPT_ID_MIN && id <= ETC_KEPT_ID_MAX) || (group && id == SHRINE_GID);
}

/* The fourth field of a passwd line of LL bytes (the user's primary group); false when it has none. */
static bool line_gid(const char *line, size_t ll, unsigned long *gid) {
    const char *f = line, *end = line + ll;
    for (int k = 0; k < 3; k++) {
        f = memchr(f, ':', (size_t)(end - f));
        if (!f) return false;
        f++;
    }
    char *stop;
    *gid = strtoul(f, &stop, 10);
    return stop != f && stop <= end && (stop == end || *stop == ':');
}

/* Is there a line "NAME:" (NLEN bytes) in the first O bytes of OUT? */
static bool has_name(const char *out, size_t o, const char *name, size_t nlen) {
    for (size_t i = 0; i < o;) {
        const char *line = out + i, *nl = memchr(line, '\n', o - i);
        size_t ll = nl ? (size_t)(nl - line) + 1 : o - i;
        if (ll > nlen && !memcmp(line, name, nlen) && line[nlen] == ':') return true;
        i += ll;
    }
    return false;
}

char *etc_merge_accounts(const char *name, const char *people, size_t plen, const char *system, size_t slen, const char *pwtext, size_t *olen) {
    bool pw = !strcmp(name, "passwd"), gr = !strcmp(name, "group"), sh = !strcmp(name, "shadow");
    char *out = malloc(plen + slen + 3 + slen / 2);                     /* (a SYSTEM shadow line can grow by one byte: its empty password becomes "!") */
    if (!out) return NULL;
    size_t o = 0;
    int refused = 0;
    char first[40] = "";
    g_note[0] = 0;
    for (int pass = 0; pass < 2; pass++) {
        const char *t = pass ? system : people;
        size_t n = pass ? slen : plen;
        if (pass && !pw && !gr && !sh) break;                           /* another file: PEOPLE's text as it is */
        for (size_t i = 0; t && i < n;) {
            const char *line = t + i, *nl = memchr(line, '\n', n - i);
            size_t ll = nl ? (size_t)(nl - line) : n - i;
            const char *c1 = memchr(line, ':', ll);
            size_t nlen = c1 ? (size_t)(c1 - line) : 0;
            unsigned long id;
            bool take;
            if (!pw && !gr && !sh) take = true;
            else if (!c1) take = !pass;                                 /* a line without a name (blank) comes from PEOPLE only */
            else if (sh) {
                int k = passwd_kind(pwtext, line, nlen);
                take = pass ? k == 2 : k != 2;                          /* the people's shadow lines, and those of no passwd line yet; the others' from SYSTEM */
            } else {
                bool has = line_id(line, ll, &id);
                take = pass ? has && !kept_id(line, nlen, id, gr) : !has || kept_id(line, nlen, id, gr);
                unsigned long gid;
                if (take && pass && (reserved_id(id, gr) || (pw && (!line_gid(line, ll, &gid) || reserved_id(gid, true))))) {
                    take = false;                                       /* an id TouhouOS keeps for itself, under another name (F3) */
                    if (!refused++) snprintf(first, sizeof first, "%.*s", (int)(nlen < 32 ? nlen : 32), line);
                }
            }
            if (take && pass && has_name(out, o, line, nlen)) take = false;     /* a name the people's side has already */
            if (take) {
                const char *c2 = sh && pass ? memchr(c1 + 1, ':', ll - nlen - 1) : NULL;
                if (c2 == c1 + 1) {                                     /* SYSTEM's account with an empty password: locked ("!"), as su and login take "" for none */
                    memcpy(out + o, line, nlen + 1);
                    o += nlen + 1;
                    out[o++] = '!';
                    memcpy(out + o, c2, ll - nlen - 1);
                    o += ll - nlen - 1;
                } else {
                    memcpy(out + o, line, ll);
                    o += ll;
                }
                out[o++] = '\n';
            }
            i += ll + (nl ? 1 : 0);
        }
    }
    int dropped = 0;                                                    /* members of the volume's groups that are TouhouOS's accounts, left out */
    char first_out[80] = "";
    if (gr) o = people_out_of_volume_groups(out, o, pwtext, &dropped, first_out, sizeof first_out);
    if (dropped) note("%d member%s of the volume's groups left out (%s first): root and the people join a group of the distribution at run time only", dropped,
                      dropped == 1 ? "" : "s", first_out);
    out[o] = 0;
    *olen = o;
    if (refused) note("%d %s line%s of the volume left out (%s first): their ids are TouhouOS's own (0, the shrine's 100, the people's %d-%d)", refused, name,
                      refused == 1 ? "" : "s", first, ETC_KEPT_ID_MIN, ETC_KEPT_ID_MAX);
    return out;
}

char *etc_volume_text(const char *name, const void *data, size_t len, size_t *olen) {
    size_t klen = 0;
    char *kept = without_ram_accounts(name, data, len, &klen);          /* the accounts in RAM only stay there (kept_id) */
    if (!kept) {
        if (!(kept = malloc(len + 1))) return NULL;
        memcpy(kept, data, len);
        kept[len] = 0;
        klen = len;
    }
    if (!strcmp(name, "passwd") && respell(&kept, &klen, false) < 0) {   /* TouhouOS's own shells in the spelling an older build reads (respell) */
        free(kept);                                                     /* (it only shortens; EFBIG cannot happen, ENOMEM can) */
        return NULL;
    }
    *olen = klen;
    return kept;
}

/* The line "NAME:..." of a shadow TEXT of TLEN bytes: its password field (after the first colon, up to the second) in *HASH and *HLEN; false without one. */
static bool shadow_hash(const char *text, size_t tlen, const char *name, size_t nlen, const char **hash, size_t *hlen) {
    for (size_t i = 0; i < tlen;) {
        const char *line = text + i, *nl = memchr(line, '\n', tlen - i);
        size_t ll = nl ? (size_t)(nl - line) : tlen - i;
        if (ll > nlen && !memcmp(line, name, nlen) && line[nlen] == ':') {
            const char *h = line + nlen + 1, *c = memchr(h, ':', ll - nlen - 1);
            *hash = h;
            *hlen = c ? (size_t)(c - h) : ll - nlen - 1;
            return true;
        }
        i += ll + (nl ? 1 : 0);
    }
    return false;
}

/* Is NAME (NLEN bytes) one of the space-separated names of LIST? */
static bool in_list(const char *list, const char *name, size_t nlen) {
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, ' ');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == nlen && !memcmp(p, name, nlen)) return true;
        p = e ? e + 1 : NULL;
    }
    return false;
}

int etc_shadow_changes(const char *now, size_t nlen, const char *before, size_t blen, const char *only, char *who, size_t whocap) {
    int changed = 0;
    if (whocap) who[0] = 0;
    for (size_t i = 0; now && i < nlen;) {
        const char *line = now + i, *nl = memchr(line, '\n', nlen - i), *c1;
        size_t ll = nl ? (size_t)(nl - line) : nlen - i;
        i += ll + (nl ? 1 : 0);
        if (!(c1 = memchr(line, ':', ll)) || c1 == line) continue;
        size_t name_len = (size_t)(c1 - line), h1len, h2len;
        const char *h1, *h2;
        if (only && !in_list(only, line, name_len)) continue;
        if (!shadow_hash(now, nlen, line, name_len, &h1, &h1len) || !shadow_hash(before, before ? blen : 0, line, name_len, &h2, &h2len)) continue;
        if (h1len == h2len && !memcmp(h1, h2, h1len)) continue;
        size_t used = strlen(who);
        if (used + name_len + 2 < whocap) snprintf(who + used, whocap - used, "%s%.*s", used ? " " : "", (int)name_len, line);
        changed++;
    }
    return changed;
}

static int keep_on_volume(const char *name, const void *data, size_t len) {
    int ro;
    if (!etc_volume_present(&ro)) return 0;                           /* no volume: /etc is all there is, as before */
    if (ro) { note("the HUMANVILLAGE volume is mounted read-only (it was not cleanly unmounted), so it cannot keep %s", name); errno = EROFS; return 1; }
    if ((mkdir("/HumanVillage/.system", 0700) < 0 && errno != EEXIST) || (mkdir(ETC_KEEP_DIR, 0700) < 0 && errno != EEXIST)) {
        note("cannot make %s: %s", ETC_KEEP_DIR, strerror(errno));
        return 1;
    }
    char path[128];
    snprintf(path, sizeof path, "%s/%s", ETC_KEEP_DIR, name);
    size_t klen = 0;
    char *kept = etc_volume_text(name, data, len, &klen);               /* root and the people only, TouhouOS's shells in the old spelling */
    if (!kept) { note("cannot keep %s: %s", path, strerror(errno)); return 1; }
    int rc = etc_write_atomic(path, kept, klen, etc_file_mode(name), 1);
    free(kept);
    if (rc < 0) {
        note("cannot write %s: %s", path, strerror(errno));
        return 1;
    }
    return 0;
}

int etc_commit_ram(const char *name, const void *data, size_t len) {
    g_note[0] = 0;
    char why[120];
    if (etc_validate(name, data, len, why, sizeof why) < 0) {
        note("%s: %s", name, why);
        errno = EINVAL;
        return -1;
    }
    const char *path = etc_live_path(name);
    if (etc_write_atomic(path, data, len, etc_file_mode(name), 0) < 0) {
        note("cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

int etc_commit(const char *name, const void *data, size_t len) {
    g_note[0] = 0;
    char why[120];
    if (etc_validate(name, data, len, why, sizeof why) < 0) {
        note("%s: %s", name, why);
        errno = EINVAL;
        return -1;
    }
    const char *path = etc_live_path(name);
    if (etc_write_atomic(path, data, len, etc_file_mode(name), 0) < 0) {
        note("cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    return keep_on_volume(name, data, len);
}

static char *read_small(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    char *buf = malloc(ETC_MAX_BYTES + 1);
    size_t got = 0;
    ssize_t n = 0;
    while (buf && got <= ETC_MAX_BYTES && (n = read(fd, buf + got, ETC_MAX_BYTES + 1 - got)) > 0) got += (size_t)n;
    int e = errno;
    close(fd);
    if (!buf || n < 0) { free(buf); errno = buf ? e : ENOMEM; return NULL; }
    *len = got;
    return buf;
}

int etc_save(const char *name) {
    g_note[0] = 0;
    if (!etc_is_kept(name)) { note("%s is not one of the kept files", name); errno = EINVAL; return -1; }
    char why[120];
    const char *path = etc_live_path(name);
    size_t len = 0;
    char *data = read_small(path, &len);
    if (!data) { note("cannot read %s: %s", path, strerror(errno)); return -1; }
    int rc;
    if (etc_validate(name, data, len, why, sizeof why) < 0) { note("%s: %s", path, why); errno = EINVAL; rc = -1; }
    else if (!etc_volume_present(NULL)) { note("there is no HUMANVILLAGE volume to keep it on"); errno = ENODEV; rc = 1; }
    else rc = keep_on_volume(name, data, len);
    free(data);
    return rc;
}

int etc_forget(const char *name) {
    g_note[0] = 0;
    if (!etc_is_kept(name)) { errno = EINVAL; return -1; }
    char path[128];
    snprintf(path, sizeof path, "%s/%s", ETC_KEEP_DIR, name);
    if (unlink(path) < 0) return -1;
    sync();
    return 0;
}

/* ------------------------------------------------------------------------------------------------ boot */

void etc_snapshot(EtcSnapshot *snap) {
    for (int i = 0; etc_kept_names[i] && i < 8; i++) {
        struct stat st;
        if (stat(etc_live_paths[i], &st) == 0) { snap->mtime[i] = (long)st.st_mtime; snap->size[i] = (long)st.st_size; }
        else snap->mtime[i] = snap->size[i] = -1;
    }
}

/* The kept copy at PATH if it can be read and is well-formed. Otherwise NULL, with the reason in `why` ("cannot read it: I/O
 * error", "line 3: ...") or an empty `why` when there is no such file. */
static char *usable_copy(const char *name, const char *path, size_t *len, char *why, size_t whylen) {
    char *data = read_small(path, len);
    if (!data) {
        if (errno == ENOENT) why[0] = 0;
        else snprintf(why, whylen, "cannot read it: %s", strerror(errno));
        return NULL;
    }
    if (etc_validate(name, data, *len, why, whylen) < 0) { free(data); return NULL; }
    return data;
}

int etc_restore(const EtcSnapshot *snap, void (*log)(const char *line)) {
    if (!etc_volume_present(NULL)) return -1;
    char done[160] = "", line[240];
    int restored = 0, found = 0;
    EtcSnapshot now;
    if (snap) etc_snapshot(&now);
    for (int i = 0; etc_kept_names[i]; i++) {
        const char *name = etc_kept_names[i], *dst = etc_live_paths[i];
        char src[128], alt[136], why[120], why_alt[120];
        snprintf(src, sizeof src, "%s/%s", ETC_KEEP_DIR, name);
        snprintf(alt, sizeof alt, "%s.new", src);
        size_t len = 0;
        char *data = usable_copy(name, src, &len, why, sizeof why);
        bool from_alt = false;
        if (!data) {
            /* A power cut inside etc_write_atomic(), on a FAT driver that frees the replaced file's clusters before its entry is
             * rewritten, can leave NAME pointing at free clusters while NAME.new is complete (it was synced before the rename). */
            data = usable_copy(name, alt, &len, why_alt, sizeof why_alt);
            from_alt = data != NULL;
        }
        if (!data && !why[0]) continue;                                   /* not kept: the initrd default, nothing to say */
        found++;
        /* The volume keeps TouhouOS's own shells as /bin/NAME, the spelling of the systems before the programs moved (respell): they are
         * read as /ScarletDevilMansion/bin/NAME in the live file only, and the kept copy stays in the old spelling, so an update that is
         * rolled back (docs/UPDATE.md) still finds its own shells there. */
        int moved = data ? etc_migrate(name, &data, &len) : 0;
        if (moved < 0) {
            snprintf(line, sizeof line, "%s: its shells cannot be read as TouhouOS's own (%s): %s names them as kept", src, strerror(errno), dst);
            if (log) log(line);
        }
        /* The account files have two owners (docs/UNIFIED_ROOT.md, phase 4): the kept copy brings root and the people, the live file keeps every other account (on
         * the OUTSIDEWORLD volume those of the distribution and its packages, which outlive a restart there; from the initrd, none). passwd comes before shadow
         * in etc_kept_names, so shadow is sorted by the passwd just restored. A merge that is not well-formed leaves the live file alone. */
        bool accounts = !strcmp(name, "passwd") || !strcmp(name, "group") || !strcmp(name, "shadow");
        if (data && accounts) {
            size_t llen = 0, plen = 0, mlen = 0;
            char *live = read_small(dst, &llen), *pw = !strcmp(name, "shadow") ? read_small("/etc/passwd", &plen) : NULL;
            if (live && llen > ETC_MAX_BYTES) { free(live); live = NULL; llen = 0; }
            if (pw && plen > ETC_MAX_BYTES) { free(pw); pw = NULL; }
            if (pw) pw[plen] = 0;
            char *merged = etc_merge_accounts(name, data, len, live, llen, pw ? pw : "", &mlen), mwhy[120];
            free(live);
            free(pw);
            if (merged && mlen != len && etc_validate(name, merged, mlen, mwhy, sizeof mwhy) < 0) {
                snprintf(line, sizeof line, "%s with the accounts of %s is not well-formed (%s): %s is left as it is", src, dst, mwhy, dst);
                if (log) log(line);
                free(merged);
                free(data);
                continue;
            }
            if (merged) { free(data); data = merged; len = mlen; }
        }
        if (snap && (now.mtime[i] != snap->mtime[i] || now.size[i] != snap->size[i])) {
            snprintf(line, sizeof line, "%s changed since boot, so the copy in %s is not put over it", dst, ETC_KEEP_DIR);
        } else if (!data) {
            snprintf(line, sizeof line, "%s is damaged (%s): Keine falls back to the initrd default", src, why);
        } else if (etc_write_atomic(dst, data, len, etc_file_mode(name), 0) < 0) {
            snprintf(line, sizeof line, "cannot restore %s (%s): the initrd default stays", dst, strerror(errno));
        } else {
            restored++;
            size_t used = strlen(done);
            snprintf(done + used, sizeof done - used, " %s", name);
            if (from_alt && why[0]) snprintf(line, sizeof line, "%s is damaged (%s): the complete %s.new written just before is used", src, why, name);
            else if (from_alt) snprintf(line, sizeof line, "%s is missing: the complete %s.new written just before is used", src, name);
            else line[0] = 0;
            if (line[0] && log) log(line);
            if (moved > 0)
                snprintf(line, sizeof line, "%s names %d of TouhouOS's shells as /bin/NAME, the spelling an older build reads: %s has them in %s",
                         from_alt ? alt : src, moved, dst, SDM);
            else line[0] = 0;
        }
        if (line[0] && log) log(line);
        free(data);
    }
    if (log) {
        if (restored) snprintf(line, sizeof line, "/etc restored from the Human Village's records (%s):%s", ETC_KEEP_DIR, done);
        else if (!found) snprintf(line, sizeof line, "no records kept in %s: /etc keeps the initrd defaults", ETC_KEEP_DIR);
        if (restored || !found) log(line);
    }
    return restored;
}

int etc_reload_homes(void) {
    if (!etc_volume_present(NULL)) return 0;
    int fd = open("/HumanVillage", O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = ioctl(fd, FATIOC_USERS_RELOAD, (void *)0);
    int e = errno;
    close(fd);
    errno = e;
    return rc;
}
