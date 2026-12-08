/*
 * A cookie jar in memory for libhttp: RFC 6265 sections 5.1 to 5.4 (Set-Cookie with Expires, Max-Age, Domain, Path, Secure and
 * HttpOnly; the Cookie header for a request) and the parts of its successor draft (RFC 6265bis) that browsers apply: SameSite
 * (Strict, Lax, None; a cookie without it is Lax), SameSite=None only with Secure, Secure cookies only from secure origins and
 * left alone by insecure ones, the __Secure- and __Host- name prefixes, and the "non-HTTP API" (a page's document.cookie), which
 * neither reads nor writes HttpOnly cookies.
 *
 * Callers that are not browsers use http_jar_set and http_jar_header: the HTTP API, same-site. The browser describes each use with
 * an HttpCookieContext. The jar has no lock: a program that uses it from several threads serialises the calls (the browser does).
 *
 * The jar lives in memory; a program keeps it across runs with http_jar_get and http_jar_put (the browser's cookie file), and
 * http_jar_changes says when there is something new to keep. An expiry is at most 400 days away (6265bis 5.6.1).
 *
 * Not done: the public suffix list (a Domain attribute without a dot is refused, which stops "com" but not "co.uk"). Limits: 600
 * cookies (the oldest goes), 50 per domain, a name and value of 4096 bytes together.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <http.h>

#define MAX_COOKIES 600
#define MAX_PER_DOMAIN 50
#define MAX_AGE_DAYS 400                                         /* 6265bis 5.6.1/5.6.2: an expiry is at most 400 days away */

enum { SS_DEFAULT = HTTP_SAMESITE_DEFAULT, SS_NONE = HTTP_SAMESITE_NONE, SS_LAX = HTTP_SAMESITE_LAX, SS_STRICT = HTTP_SAMESITE_STRICT };

typedef HttpCookie cookie;                                       /* expires 0: until the program ends; order: creation, for ties */

struct HttpCookieJar {
    cookie *c;                                                   /* grows as cookies come: a full jar is 3.4 MB, most stay small */
    int n, cap;
    uint64_t next;
    uint64_t changes;
};

HttpCookieJar *http_jar_new(void) { return calloc(1, sizeof(HttpCookieJar)); }
void http_jar_free(HttpCookieJar *j) { if (j) free(j->c); free(j); }
int http_jar_count(const HttpCookieJar *j) { return j ? j->n : 0; }
uint64_t http_jar_changes(const HttpCookieJar *j) { return j ? j->changes : 0; }

int http_jar_get(const HttpCookieJar *j, int i, HttpCookie *out) {
    if (!j || i < 0 || i >= j->n) return 0;
    *out = j->c[i];
    return 1;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int ieqn(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return 0;
    return 1;
}

static void trim(const char **s, size_t *n) {
    while (*n && (**s == ' ' || **s == '\t')) { (*s)++; (*n)--; }
    while (*n && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t')) (*n)--;
}

static int is_ipv4(const char *h) {
    int dots = 0;
    for (; *h; h++) {
        if (*h == '.') dots++;
        else if (*h < '0' || *h > '9') return 0;
    }
    return dots == 3;
}

/* Public suffixes of more than one label that many sites live under: the second-level ones of the countries that register below
 * them, and the common hosting suffixes whose subdomains belong to different people. A short list, not the Public Suffix List
 * (which has about 10 000 rules): the browser's security review of 2026-12-08 (F18) found Domain=co.uk and github.io taken. */
static const char *const multi_suffix[] = {
    "ac.at", "co.at", "gv.at", "or.at",
    "asn.au", "com.au", "edu.au", "gov.au", "id.au", "net.au", "org.au",
    "com.ar", "edu.ar", "gob.ar", "net.ar", "org.ar",
    "com.br", "edu.br", "gov.br", "net.br", "org.br",
    "ac.cn", "com.cn", "edu.cn", "gov.cn", "net.cn", "org.cn",
    "com.es", "edu.es", "gob.es", "nom.es", "org.es",
    "com.hk", "edu.hk", "gov.hk", "idv.hk", "net.hk", "org.hk",
    "ac.id", "co.id", "go.id", "my.id", "or.id", "web.id",
    "ac.il", "co.il", "gov.il", "net.il", "org.il",
    "ac.in", "co.in", "edu.in", "firm.in", "gen.in", "gov.in", "ind.in", "net.in", "org.in", "res.in",
    "ac.jp", "ad.jp", "co.jp", "ed.jp", "go.jp", "gr.jp", "lg.jp", "ne.jp", "or.jp",
    "ac.kr", "co.kr", "go.kr", "ne.kr", "or.kr", "re.kr",
    "com.mx", "edu.mx", "gob.mx", "net.mx", "org.mx",
    "com.my", "edu.my", "gov.my", "net.my", "org.my",
    "ac.nz", "co.nz", "geek.nz", "govt.nz", "net.nz", "org.nz", "school.nz",
    "com.ph", "edu.ph", "gov.ph", "net.ph", "org.ph",
    "com.pl", "net.pl", "org.pl",
    "com.pt", "edu.pt", "gov.pt", "org.pt",
    "com.sg", "edu.sg", "gov.sg", "net.sg", "org.sg",
    "bel.tr", "com.tr", "edu.tr", "gov.tr", "net.tr", "org.tr",
    "com.tw", "edu.tw", "gov.tw", "idv.tw", "net.tw", "org.tw",
    "com.ua", "edu.ua", "gov.ua", "net.ua", "org.ua",
    "ac.uk", "co.uk", "gov.uk", "ltd.uk", "me.uk", "net.uk", "nhs.uk", "org.uk", "plc.uk", "police.uk", "sch.uk",
    "com.vn", "edu.vn", "gov.vn", "net.vn", "org.vn",
    "ac.za", "co.za", "gov.za", "net.za", "org.za", "web.za",
    "appspot.com", "azurewebsites.net", "blogspot.com", "cloudfront.net", "codeberg.page", "firebaseapp.com", "fly.dev",
    "github.io", "gitlab.io", "glitch.me", "herokuapp.com", "netlify.app", "ngrok-free.app", "ngrok.io", "onrender.com",
    "pages.dev", "s3.amazonaws.com", "vercel.app", "web.app", "workers.dev",
    NULL };

int http_public_suffix(const char *domain) {
    size_t n = domain ? strlen(domain) : 0;
    if (n && domain[n - 1] == '.') n--;                              /* "com." is "com" (a host written with its root's dot) */
    if (!n) return 1;
    if (!memchr(domain, '.', n)) return !is_ipv4(domain);           /* a single label: a top-level domain */
    for (int i = 0; multi_suffix[i]; i++)
        if (strlen(multi_suffix[i]) == n && !strncmp(multi_suffix[i], domain, n)) return 1;
    return 0;
}

/* RFC 6265 5.1.3 */
static int domain_match(const char *host, const char *domain) {
    size_t hl = strlen(host), dl = strlen(domain);
    if (hl == dl) return strcmp(host, domain) == 0;
    return hl > dl && host[hl - dl - 1] == '.' && strcmp(host + hl - dl, domain) == 0 && !is_ipv4(host);
}

/* RFC 6265 5.1.4 */
static int path_match(const char *req, size_t rlen, const char *cpath) {
    size_t cl = strlen(cpath);
    if (rlen < cl || memcmp(req, cpath, cl) != 0) return 0;
    return rlen == cl || cpath[cl - 1] == '/' || req[cl] == '/';
}

static void default_path(const HttpUrl *u, char *out, size_t cap) {
    size_t n = strcspn(u->path, "?");
    size_t last = 0;
    for (size_t i = 0; i < n; i++)
        if (u->path[i] == '/') last = i;
    if (last == 0) snprintf(out, cap, "/");
    else snprintf(out, cap, "%.*s", (int)last, u->path);
}

/* https, and the hosts browsers treat as potentially trustworthy although plain (the machine itself) */
static int secure_origin(const HttpUrl *u) {
    return strcmp(u->scheme, "https") == 0 || strcmp(u->host, "localhost") == 0 || strcmp(u->host, "127.0.0.1") == 0 || strcmp(u->host, "::1") == 0 ||
           strcmp(u->host, "[::1]") == 0;
}

/* RFC 6265 5.1.1, the parts that matter: a time hh:mm:ss, a day 1-31, a month name, a year (two digits: 70-99 are 19xx) */
static int64_t cookie_date(const char *s, size_t n) {
    static const char *months = "janfebmaraprmayjunjulaugsepoctnovdec";
    int hh = -1, mi = -1, ss = -1, day = -1, mon = -1, year = -1;
    size_t i = 0;
    while (i < n) {
        while (i < n && !((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || s[i] == ':')) i++;
        size_t b = i;
        while (i < n && ((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || s[i] == ':')) i++;
        size_t len = i - b;
        const char *t = s + b;
        if (!len) continue;
        int a, c, d;
        if (hh < 0 && len >= 5 && sscanf(t, "%d:%d:%d", &a, &c, &d) == 3) { hh = a; mi = c; ss = d; continue; }
        if (mon < 0 && len >= 3) {
            int found = -1;
            for (int k = 0; k < 12; k++)
                if (ieqn(t, months + 3 * k, 3)) found = k;
            if (found >= 0) { mon = found + 1; continue; }
        }
        if (t[0] >= '0' && t[0] <= '9') {
            int v = 0, digits = 0;
            while (digits < (int)len && t[digits] >= '0' && t[digits] <= '9') v = v * 10 + (t[digits++] - '0');
            if (day < 0 && digits <= 2) { day = v; continue; }
            if (year < 0 && (digits == 2 || digits == 4)) { year = digits == 2 ? (v >= 70 ? 1900 + v : 2000 + v) : v; continue; }
        }
    }
    if (hh < 0 || hh > 23 || mi > 59 || ss > 59 || day < 1 || day > 31 || mon < 1 || year < 1601) return -1;
    int64_t y = year - (mon <= 2);                                   /* days from civil */
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (mon > 2 ? mon - 3 : mon + 9) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (era * 146097 + doe - 719468) * 86400 + hh * 3600 + mi * 60 + ss;
}

static const HttpCookieContext http_same_site = { 0, 0, 0 };

static void drop(HttpCookieJar *j, int i) { j->c[i] = j->c[--j->n]; j->changes++; }

/* room for one more: the expired ones go first, then the oldest of a domain past its 50, then the oldest of all past 600 */
/* (protect: what the cookie that needs the room may not push out: PROTECT_HTTP_ONLY for a page's document.cookie, PROTECT_SECURE
 * for a cookie from an insecure origin; it may evict only cookies it could have replaced itself, else a script could evict a
 * server's HttpOnly cookie and plant its own of that name, review F8. 0 when there is no room for it) */
enum { PROTECT_HTTP_ONLY = 1, PROTECT_SECURE = 2 };

static int evictable(const cookie *k, int protect) {
    return !((protect & PROTECT_HTTP_ONLY) && k->http_only) && !((protect & PROTECT_SECURE) && k->secure);
}

static int make_room(HttpCookieJar *j, const char *domain, int64_t now, int protect) {
    for (int i = 0; i < j->n; i++)
        if (j->c[i].expires && j->c[i].expires <= now) drop(j, i--);
    int same = 0, old = -1;
    for (int i = 0; i < j->n; i++)
        if (!strcmp(j->c[i].domain, domain)) {
            same++;
            if (evictable(&j->c[i], protect) && (old < 0 || j->c[i].order < j->c[old].order)) old = i;
        }
    if (same >= MAX_PER_DOMAIN) {
        if (old < 0) return 0;                                       /* (every cookie there is one it may not push out) */
        drop(j, old);
    } else if (j->n == MAX_COOKIES) {
        old = -1;
        for (int i = 0; i < j->n; i++)
            if (evictable(&j->c[i], protect) && (old < 0 || j->c[i].order < j->c[old].order)) old = i;
        if (old < 0) return 0;
        drop(j, old);
    }
    if (j->n == j->cap) {
        int cap = j->cap ? j->cap * 2 : 16;
        if (cap > MAX_COOKIES) cap = MAX_COOKIES;
        cookie *grown = realloc(j->c, (size_t)cap * sizeof *grown);
        if (!grown) return 0;                                        /* out of memory: no room */
        j->c = grown;
        j->cap = cap;
    }
    return 1;
}

void http_jar_put(HttpCookieJar *j, const HttpCookie *c, int64_t now) {
    if (!j || !c || !c->name[0] || !c->domain[0] || c->path[0] != '/') return;
    if (c->expires && c->expires <= now) return;
    if (memchr(c->name, 0, sizeof c->name) == NULL || memchr(c->value, 0, sizeof c->value) == NULL ||
        memchr(c->domain, 0, sizeof c->domain) == NULL || memchr(c->path, 0, sizeof c->path) == NULL) return;   /* not terminated: not ours */
    for (int i = 0; i < j->n; i++)                                   /* the same cookie twice: the later one wins */
        if (!strcmp(j->c[i].name, c->name) && !strcmp(j->c[i].domain, c->domain) && !strcmp(j->c[i].path, c->path) && j->c[i].host_only == c->host_only) drop(j, i--);
    if (!make_room(j, c->domain, now, 0)) return;
    cookie k = *c;
    if (k.same_site < SS_DEFAULT || k.same_site > SS_STRICT) k.same_site = SS_DEFAULT;
    int64_t most = now + (int64_t)MAX_AGE_DAYS * 86400;
    if (k.expires > most) k.expires = most;
    k.order = j->next++;
    j->c[j->n++] = k;
    j->changes++;
}

void http_jar_set_ctx(HttpCookieJar *j, const HttpUrl *from, const char *sc, int64_t now, const HttpCookieContext *cx) {
    if (!j || !from || !sc) return;
    if (!cx) cx = &http_same_site;
    size_t total = strlen(sc), first = strcspn(sc, ";");
    const char *nv = sc;
    size_t nvl = first;
    const char *eq = memchr(nv, '=', nvl);
    if (!eq) return;                                                 /* no name=value: ignored (5.2 step 2) */
    const char *name = nv, *value = eq + 1;
    size_t nl = (size_t)(eq - nv), vl = nvl - nl - 1;
    trim(&name, &nl);
    trim(&value, &vl);
    if (nl == 0 || nl >= sizeof ((cookie *)0)->name || vl >= sizeof ((cookie *)0)->value || nl + vl > 4096) return;
    for (size_t q = 0; q < nl + vl; q++) {                           /* control characters end the cookie (6265bis 5.6 step 1) */
        unsigned char ch = (unsigned char)(q < nl ? name[q] : value[q - nl]);
        if (ch < 0x20 && ch != '\t') return;
        if (ch == 0x7F) return;
    }
    cookie k;
    memset(&k, 0, sizeof k);
    memcpy(k.name, name, nl);
    memcpy(k.value, value, vl);
    int64_t max_age = 0, expires = 0;
    int have_max_age = 0, have_expires = 0, have_domain = 0, have_path = 0;
    char domain[HTTP_MAX_HOST] = "";
    default_path(from, k.path, sizeof k.path);
    for (size_t i = first; i < total;) {
        i++;                                                         /* past ';' */
        size_t e = i + strcspn(sc + i, ";");
        const char *a = sc + i, *av = NULL;
        size_t al = e - i, avl = 0;
        const char *aeq = memchr(a, '=', al);
        if (aeq) { av = aeq + 1; avl = al - (size_t)(aeq - a) - 1; al = (size_t)(aeq - a); trim(&av, &avl); }
        trim(&a, &al);
        if (avl > 1024) { i = e; continue; }                         /* an attribute value longer than 1024 bytes is ignored (6265bis) */
        if (al == 7 && ieqn(a, "expires", 7) && av) {
            int64_t t = cookie_date(av, avl);
            if (t >= 0) { expires = t; have_expires = 1; }
        } else if (al == 7 && ieqn(a, "max-age", 7) && av && avl) {
            int neg = av[0] == '-', ok = 1;
            int64_t v = 0;
            for (size_t q = neg; q < avl; q++) {
                if (av[q] < '0' || av[q] > '9') { ok = 0; break; }
                if (v < 1000000000000LL) v = v * 10 + (av[q] - '0');
            }
            if (ok) { max_age = neg ? -v : v; have_max_age = 1; }
        } else if (al == 6 && ieqn(a, "domain", 6) && av && avl) {
            if (av[0] == '.') { av++; avl--; }
            if (avl && avl < sizeof domain) {
                for (size_t q = 0; q < avl; q++) domain[q] = (char)lower((unsigned char)av[q]);
                domain[avl] = 0;
                have_domain = 1;
            }
        } else if (al == 4 && ieqn(a, "path", 4)) {
            if (av && avl && av[0] == '/' && avl < sizeof k.path) { memcpy(k.path, av, avl); k.path[avl] = 0; have_path = 1; }
            else default_path(from, k.path, sizeof k.path);
        } else if (al == 6 && ieqn(a, "secure", 6)) {
            k.secure = 1;
        } else if (al == 8 && ieqn(a, "httponly", 8)) {
            k.http_only = 1;
        } else if (al == 8 && ieqn(a, "samesite", 8)) {
            if (av && avl == 4 && ieqn(av, "none", 4)) k.same_site = SS_NONE;
            else if (av && avl == 3 && ieqn(av, "lax", 3)) k.same_site = SS_LAX;
            else if (av && avl == 6 && ieqn(av, "strict", 6)) k.same_site = SS_STRICT;
            else k.same_site = SS_DEFAULT;                           /* an unknown value: as if there were none */
        }
        i = e;
    }
    if (k.secure && !secure_origin(from)) return;                    /* Secure cookies only from secure origins (6265bis 5.7 step 8) */
    if (cx->script && k.http_only) return;                           /* a script cannot make an HttpOnly cookie */
    if (k.same_site == SS_NONE && !k.secure) return;                 /* SameSite=None needs Secure */
    if (k.same_site != SS_NONE && cx->cross_site && !cx->top_level_get) return;   /* a cross-site subresource cannot set a SameSite cookie */
    /* the prefixes, matched without case (6265bis 4.1.3: a server that folds names must not take __SECURE-x for its own; review F19) */
    if (ieqn(k.name, "__Secure-", 9) && !(k.secure && secure_origin(from))) return;
    if (ieqn(k.name, "__Host-", 7) && !(k.secure && secure_origin(from) && !have_domain && have_path && !strcmp(k.path, "/"))) return;
    if (domain[0] && http_public_suffix(domain)) {                   /* 5.3 step 5: a public suffix is no cookie's domain (review F18) ... */
        if (strcmp(domain, from->host) != 0) return;
        domain[0] = 0;                                               /* ... except the host's own name: then the cookie is the host's alone */
    }
    if (domain[0]) {
        if (!domain_match(from->host, domain)) return;               /* 5.3 step 6 */
        snprintf(k.domain, sizeof k.domain, "%s", domain);
    } else {
        k.host_only = 1;
        snprintf(k.domain, sizeof k.domain, "%s", from->host);
    }
    if (have_max_age) k.expires = max_age <= 0 ? 1 : now + max_age;
    else if (have_expires) k.expires = expires > 0 ? expires : 1;
    if (k.expires > now + (int64_t)MAX_AGE_DAYS * 86400) k.expires = now + (int64_t)MAX_AGE_DAYS * 86400;
    /* an insecure origin leaves alone the Secure cookies of the same name whose domain and path cover this one (6265bis 5.7 step 15) */
    if (!k.secure && !secure_origin(from))
        for (int i = 0; i < j->n; i++)
            if (j->c[i].secure && !strcmp(j->c[i].name, k.name) && (domain_match(k.domain, j->c[i].domain) || domain_match(j->c[i].domain, k.domain)) &&
                path_match(k.path, strlen(k.path), j->c[i].path)) return;
    int idx = -1;
    for (int i = 0; i < j->n; i++)
        if (!strcmp(j->c[i].name, k.name) && !strcmp(j->c[i].domain, k.domain) && !strcmp(j->c[i].path, k.path) && j->c[i].host_only == k.host_only) idx = i;
    if (idx >= 0 && cx->script && j->c[idx].http_only) return;      /* a script cannot replace or delete an HttpOnly cookie */
    if (k.expires && k.expires <= now) {                             /* an expiry in the past deletes */
        if (idx >= 0) drop(j, idx);
        return;
    }
    if (idx >= 0) {
        k.order = j->c[idx].order;                                   /* a replaced cookie keeps its creation time (5.3 step 11) */
        j->c[idx] = k;
        j->changes++;
        return;
    }
    if (!make_room(j, k.domain, now, (cx->script ? PROTECT_HTTP_ONLY : 0) | (secure_origin(from) ? 0 : PROTECT_SECURE))) return;   /* no room */
    k.order = j->next++;
    j->c[j->n++] = k;
    j->changes++;
}

void http_jar_set(HttpCookieJar *j, const HttpUrl *from, const char *sc, int64_t now) { http_jar_set_ctx(j, from, sc, now, NULL); }

int http_jar_header_ctx(HttpCookieJar *j, const HttpUrl *to, int64_t now, const HttpCookieContext *cx, char *buf, size_t cap) {
    if (cap) buf[0] = 0;
    if (!j || !to || cap == 0) return 0;
    if (!cx) cx = &http_same_site;
    size_t rlen = strcspn(to->path, "?");
    int secure = secure_origin(to);
    const cookie *pick[MAX_COOKIES];
    int n = 0;
    for (int i = 0; i < j->n; i++) {
        const cookie *k = &j->c[i];
        if (k->expires && k->expires <= now) continue;
        if (k->host_only ? strcmp(to->host, k->domain) != 0 : !domain_match(to->host, k->domain)) continue;
        if (!path_match(to->path, rlen, k->path) || (k->secure && !secure)) continue;
        if (k->http_only && cx->script) continue;                    /* document.cookie does not see HttpOnly cookies */
        if (cx->cross_site && k->same_site != SS_NONE && (k->same_site == SS_STRICT || !cx->top_level_get)) continue;
        pick[n++] = k;
    }
    for (int a = 1; a < n; a++)                                      /* longer paths first, then older (5.4 step 2) */
        for (int b = a; b > 0; b--) {
            size_t la = strlen(pick[b]->path), lb = strlen(pick[b - 1]->path);
            if (la > lb || (la == lb && pick[b]->order < pick[b - 1]->order)) {
                const cookie *t = pick[b]; pick[b] = pick[b - 1]; pick[b - 1] = t;
            } else {
                break;
            }
        }
    size_t o = 0;
    int used = 0;
    for (int i = 0; i < n; i++) {
        int w = snprintf(buf + o, cap - o, "%s%s=%s", used ? "; " : "", pick[i]->name, pick[i]->value);
        if (w < 0 || (size_t)w >= cap - o) break;
        o += (size_t)w;
        used++;
    }
    return used;
}

int http_jar_header(HttpCookieJar *j, const HttpUrl *to, int64_t now, char *buf, size_t cap) { return http_jar_header_ctx(j, to, now, NULL, buf, cap); }
