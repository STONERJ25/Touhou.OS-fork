/*
 * The text of a forwarding: "-L [bind:]port:host:hostport", "-R [bind:]port:host:hostport", "-D [bind:]port" (RFC 4254 section 7 for
 * what they mean; the spelling is the one ssh(1) documents). Colons separate the fields, so an IPv6 address, which is made of colons,
 * is written in square brackets, as in a URL (RFC 3986 3.2.2):
 *
 *     -L [::1]:8080:[2001:db8::1]:80        listen on the IPv6 loopback, carry to an IPv6 literal as the server sees it
 *     -L 8080:host:80                       no address: both loopbacks, 127.0.0.1 and ::1
 *     -L *:8080:host:80  or  :8080:host:80  every address of this machine, both families
 *     -D [::]:1080                          every IPv6 address
 *
 * This file knows nothing about sockets (only strings), so tests/host/test_sshfwdspec.py builds it on the host.
 */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

bool ssh_fwd_parse(const char *spec, char kind, char *addr, int *port, char *host, int *hostport);
int ssh_fwd_bind_addrs(const char *addr, const char *out[2]);

/* Splits buf at the colons that are outside brackets (the brackets are removed: f[i] points at the bare address). Up to max fields;
 * -1 for an unclosed bracket, text after a bracket that is not a colon, or too many fields. bracketed[i] says the field was "[...]". */
static int split(char *buf, char **f, bool *bracketed, int max) {
    int n = 0;
    char *p = buf;
    for (;;) {
        if (n == max) return -1;
        bracketed[n] = false;
        if (*p == '[') {
            char *close = strchr(p, ']');
            if (!close) return -1;
            *close = 0;
            f[n] = p + 1;
            bracketed[n++] = true;
            p = close + 1;
            if (*p == 0) return n;
            if (*p != ':') return -1;
            p++;
            continue;
        }
        f[n++] = p;
        char *colon = strchr(p, ':');
        if (!colon) return n;
        *colon = 0;
        p = colon + 1;
    }
}

/* digits only, 0..65535; -1 otherwise ("80x", "", "-1", an address where a port belongs) */
static int port_of(const char *s) {
    int v = 0;
    if (!*s) return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -1;
        v = v * 10 + (*s - '0');
        if (v > 65535) return -1;
    }
    return v;
}

static bool copy(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) return false;
    memcpy(dst, src, n + 1);
    return true;
}

/* addr (64 bytes) becomes: for L and D, "localhost" (both loopbacks: no address given, or the word itself), "*" (every address of both
 * families: "*" or an empty address) or the address as written without brackets; for R, what the server is asked to listen on:
 * "localhost" when none is given, "" for "*", else the address without brackets. host (256 bytes) is the target without brackets. */
bool ssh_fwd_parse(const char *spec, char kind, char *addr, int *port, char *host, int *hostport) {
    char buf[400];
    char *f[4];
    bool br[4];
    if (!copy(buf, sizeof buf, spec)) return false;
    int n = split(buf, f, br, 4);
    int want = kind == 'D' ? 1 : 3;
    if (n != want && n != want + 1) return false;
    int i = 0;
    copy(addr, 64, "localhost");
    if (n == want + 1) {
        const char *a = f[0];
        if (br[0] && !strchr(a, ':')) return false;                 /* brackets are for IPv6 addresses */
        if (!br[0] && (!a[0] || !strcmp(a, "*"))) a = kind == 'R' ? "" : "*";
        if (!copy(addr, 64, a)) return false;
        i = 1;
    }
    if (br[i]) return false;                                        /* a bracketed address where the port belongs */
    *port = port_of(f[i]);
    if (*port < 0 || (*port == 0 && kind != 'R')) return false;     /* -R 0: the server chooses the port */
    if (kind != 'D') {
        if (br[i + 2]) return false;
        if (br[i + 1] && !strchr(f[i + 1], ':')) return false;
        if (!br[i + 1] && strchr(f[i + 1], '[')) return false;
        if (!f[i + 1][0] || !copy(host, 256, f[i + 1])) return false;
        *hostport = port_of(f[i + 2]);
        if (*hostport < 1) return false;
    }
    return true;
}

/* The addresses a local listener (L, D) binds for the parsed addr: one, or two when both families are meant. Returns the count. */
int ssh_fwd_bind_addrs(const char *addr, const char *out[2]) {
    if (!strcmp(addr, "localhost")) { out[0] = "127.0.0.1"; out[1] = "::1"; return 2; }
    if (!strcmp(addr, "*")) { out[0] = "0.0.0.0"; out[1] = "::"; return 2; }
    out[0] = addr;
    out[1] = NULL;
    return 1;
}
