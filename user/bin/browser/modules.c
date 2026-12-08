/*
 * Script modules (WHATWG HTML 8.1.3 "module scripts", 8.1.5 "import maps"; ECMA-262 16.2 for what Kosuzu does with them):
 * <script type=module>, inline and external, what they import (import declarations, export ... from, import()), import maps
 * and import.meta.url.
 *
 * Kosuzu asks its host for a module's source synchronously (JSHostHooks.load_module), while the browser's loader answers later,
 * on its threads. So a graph is fetched before it is linked: every module that arrives is scanned for the specifiers it
 * imports (a small lexer that steps over comments, strings, template literals and regular expressions) and those are fetched
 * at once, side by side. When nothing is on its way any more, the graph is linked and run through a bootstrap module
 * (`import "<the script's module>"`) whose imports the hook answers from what arrived. If the hook is asked for something the
 * scan missed, it starts that fetch and fails the attempt; Kosuzu keeps nothing of a failed load (the modules it compiled stay
 * compiled, none has run, ECMA-262 16.2.1.5.3), so the attempt is made again when the fetch is done. An import() that names a
 * module nobody fetched yet waits for it right there: the page stops meanwhile (a page that computes its import() addresses
 * pays a round trip each time), and the wait does not count against the script's budget.
 *
 * Order (HTML 13.2.7 "the end", 8.1.4.2): module scripts without async run in document order after the document is parsed,
 * before DOMContentLoaded (which waits for them, and load after it); async ones run as soon as their graph is there.
 *
 * Specifiers (HTML 8.1.5.3 "resolve a module specifier"): "/", "./" and "../" against the importing module (an inline module:
 * the document's base URL), absolute URLs as they are, anything else ("vue", "lodash/fp") through the import map, whose
 * "imports" and "scopes" are read from the <script type=importmap> elements there are when the first module needs them.
 *
 * Fetching (HTML 8.1.3.2 "fetch a single module script"): in mode cors with credentials same-origin (core_fetch_module: a module
 * of another origin goes with an Origin header and no cookies), and the answer must have a 2xx status, a JavaScript MIME type
 * (a file: module: a name ending in .js or .mjs) and, from another origin, an Access-Control-Allow-Origin that lets this page
 * use it (module_refused). The same rules hold for <script type=module src>, whose bytes the engine asks for (core.c).
 *
 * Not done: modulepreload, import attributes (JSON and CSS modules), integrity, workers.
 */
#include "scriptint.h"
#include "urls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define BRS_MAX_MODULES 1000                  /* module sources one page may ask for */
#define BRS_IMPORT_WAIT_MS 30000              /* import() of a module that was not fetched: the longest wait */

typedef struct BrsMod {
    char *url;                                /* the canonical name: an absolute URL, or the page's for an inline module */
    char *src;
    size_t len;
    uint32_t fetch_id;                        /* on its way (state 0) */
    int state;                                /* 0 on its way, 1 here, 2 failed */
    char *error;                              /* why it failed */
} BrsMod;

typedef struct BrsModJob {
    char *name;                               /* the module the script is (what the bootstrap imports) */
    WebNode *el;
    bool async, done, external;
    unsigned attempts;
} BrsModJob;

typedef struct BrsMapEntry {
    char *scope;                              /* NULL: "imports"; else the scope's URL prefix */
    char *key;                                /* a bare specifier, or a URL (absolute) */
    char *addr;                               /* an absolute URL */
} BrsMapEntry;

#define INLINE_MARK "#kyouko-module-"         /* inline modules are called <the page's URL>#kyouko-module-N */
#define BOOT_PREFIX "kyouko-boot:"

static void run_jobs(BrScript *s);

/* ---------------------------------------------------------------- the module sources */

static BrsMod *find_mod(BrScript *s, const char *url) {
    for (int i = 0; i < s->nmods; i++) if (!strcmp(s->mods[i].url, url)) return &s->mods[i];
    return NULL;
}

static BrsMod *add_mod(BrScript *s, const char *url) {
    if (s->nmods >= BRS_MAX_MODULES) return NULL;
    if (s->nmods == s->cap_mods) {
        int nc = s->cap_mods ? s->cap_mods * 2 : 16;
        BrsMod *nm = realloc(s->mods, (size_t)nc * sizeof *nm);
        if (!nm) return NULL;
        s->mods = nm;
        s->cap_mods = nc;
    }
    BrsMod *m = &s->mods[s->nmods];
    memset(m, 0, sizeof *m);
    m->url = strdup(url);
    if (!m->url) return NULL;
    s->nmods++;
    return m;
}

static void fail_mod(BrsMod *m, const char *why) {
    m->state = 2;
    free(m->error);
    m->error = strdup(why);
}

static void scan(BrScript *s, BrsMod *m);

/* HTML 8.1.3.2 "fetch a single module script": an ok status, a JavaScript MIME type (MIME Sniffing 4.6, the essences HTML lists;
 * a file: module has none, its name ends in .js or .mjs), and for a module of another origin the CORS check: core_fetch_module
 * asked in mode cors, without cookies, so Access-Control-Allow-Origin must be "*" or this page's origin. NULL: none of them
 * refuses it; else why, in why. */
static const char *module_refused(BrScript *s, const char *url, const BrResult *r, const char *headers, char *why, size_t cap) {
    const char *final = r->url[0] ? r->url : url;
    BrUrlKind k = br_url_kind(final);
    if ((k == BR_URL_HTTP || k == BR_URL_HTTPS) && (r->status < 200 || r->status > 299)) {
        snprintf(why, cap, "it was answered with status %d (a module needs a 2xx answer)", r->status);
        return why;
    }
    if (k == BR_URL_FILE) {
        size_t n = strlen(final);
        if (!(n > 3 && !strcasecmp(final + n - 3, ".js")) && !(n > 4 && !strcasecmp(final + n - 4, ".mjs"))) {
            snprintf(why, cap, "a module file's name must end in .js or .mjs");
            return why;
        }
    } else {
        static const char *const js_types[] = { "application/ecmascript", "application/javascript", "application/x-ecmascript",
                                                "application/x-javascript", "text/ecmascript", "text/javascript", "text/javascript1.0",
                                                "text/javascript1.1", "text/javascript1.2", "text/javascript1.3", "text/javascript1.4",
                                                "text/javascript1.5", "text/jscript", "text/livescript", "text/x-ecmascript",
                                                "text/x-javascript", NULL };
        char essence[64];
        size_t n = strcspn(r->content_type, ";");
        while (n && (r->content_type[n - 1] == ' ' || r->content_type[n - 1] == '\t')) n--;
        const char *t = r->content_type;
        while (n && (*t == ' ' || *t == '\t')) { t++; n--; }
        bool js = false;
        if (n < sizeof essence) {
            memcpy(essence, t, n);
            essence[n] = 0;
            for (int i = 0; js_types[i] && !js; i++) if (!strcasecmp(essence, js_types[i])) js = true;
        }
        if (!js) {
            snprintf(why, cap, "it came as \"%.80s\", not a JavaScript type (text/javascript): a module is never run from another type", r->content_type);
            return why;
        }
    }
    char origin[300], there[300];
    br_origin(s->p ? s->p->url : web_doc_url(s->doc), origin, sizeof origin);
    bool cross = false;
    const char *both[2] = { url, final };
    for (int i = 0; i < 2; i++) {
        BrUrlKind ki = br_url_kind(both[i]);
        if (ki != BR_URL_HTTP && ki != BR_URL_HTTPS) continue;
        br_origin(both[i], there, sizeof there);
        if (strcmp(there, origin)) cross = true;
    }
    if (cross) {
        char cw[300];
        if (!brs_cors_ok(headers, origin, false, cw, sizeof cw)) {
            snprintf(why, cap, "it is of another origin and its answer does not allow this page to use it (CORS: %s)", cw);
            return why;
        }
    }
    return NULL;
}

bool brs_module_refused(BrScript *s, const char *url, const BrResult *r, const char *headers, char *why, size_t cap) {
    return module_refused(s, url, r, headers, why, cap) != NULL;
}

/* the source of a module arrived (or not) */
static void arrived(BrScript *s, BrsMod *m, int status, const void *data, size_t len, const char *why) {
    m->fetch_id = 0;
    if (status < 0 || !data) { fail_mod(m, why && *why ? why : "it could not be fetched"); return; }
    m->src = malloc(len + 1);
    if (!m->src) { fail_mod(m, "out of memory"); return; }
    memcpy(m->src, data, len);
    m->src[len] = 0;
    m->len = len;
    m->state = 1;
    scan(s, m);
}

/* asks for a module's source (once per URL) */
static BrsMod *want(BrScript *s, const char *url) {
    BrsMod *m = find_mod(s, url);
    if (m) return m;
    BrUrlKind k = br_url_kind(url);
    m = add_mod(s, url);
    if (!m) return NULL;
    if (k != BR_URL_HTTP && k != BR_URL_HTTPS && k != BR_URL_FILE && k != BR_URL_DATA) { fail_mod(m, "modules come from http, https, file and data: URLs"); return m; }
    m->fetch_id = core_fetch_module(s->c, s->p, url);
    if (!m->fetch_id) fail_mod(m, "the browser refused to fetch it (a web page may not read this computer's files, an https page takes no http scripts)");
    return m;
}

/* what a module's fetch brought: refused by module_refused, or its source */
static void module_answer(BrScript *s, BrsMod *m, int status, const void *data, size_t len, const BrResult *r, const char *headers) {
    char why[600];
    if (r->error) arrived(s, m, -1, NULL, 0, r->error_text[0] ? r->error_text : "it could not be fetched");
    else if (r->truncated) arrived(s, m, -1, NULL, 0, "it is larger than the browser takes");
    else if (module_refused(s, m->url, r, headers, why, sizeof why)) arrived(s, m, -1, NULL, 0, why);
    else arrived(s, m, status, data, len, "it could not be fetched");
}

bool brs_module_fetch_done(BrScript *s, uint32_t id, int status, const void *data, size_t len) {
    for (int i = 0; i < s->nmods; i++)
        if (s->mods[i].state == 0 && s->mods[i].fetch_id == id) {
            BrResult r;
            memset(&r, 0, sizeof r);
            brl_result(s->c->loader, id, &r);
            char *h = brl_take_headers(s->c->loader, id);
            module_answer(s, &s->mods[i], status, data, len, &r, h);
            free(h);
            run_jobs(s);
            return true;
        }
    return false;
}

/* ---------------------------------------------------------------- the import map (HTML 8.1.5) */

/* the minimal JSON an import map is: objects and strings; anything else is stepped over */
typedef struct { const char *p, *e; } Json;

static void j_ws(Json *j) { while (j->p < j->e && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++; }

static char *j_string(Json *j) {
    j_ws(j);
    if (j->p >= j->e || *j->p != '"') return NULL;
    j->p++;
    size_t cap = 64, n = 0;
    char *b = malloc(cap);
    while (b && j->p < j->e && *j->p != '"') {
        unsigned c = (unsigned char)*j->p++;
        if (c == '\\' && j->p < j->e) {
            char x = *j->p++;
            if (x == 'u' && j->e - j->p >= 4) {                          /* \uXXXX as UTF-8 (surrogate pairs are rare in a map) */
                unsigned v = 0;
                for (int i = 0; i < 4; i++) { char h = j->p[i]; v = v * 16 + (unsigned)(h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0); }
                j->p += 4;
                char u[4];
                int k = v < 0x80 ? (u[0] = (char)v, 1) : v < 0x800 ? (u[0] = (char)(0xC0 | v >> 6), u[1] = (char)(0x80 | (v & 63)), 2)
                                                                   : (u[0] = (char)(0xE0 | v >> 12), u[1] = (char)(0x80 | ((v >> 6) & 63)), u[2] = (char)(0x80 | (v & 63)), 3);
                for (int i = 0; i < k; i++) { if (n + 2 > cap) { cap *= 2; char *nb = realloc(b, cap); if (!nb) { free(b); return NULL; } b = nb; } b[n++] = u[i]; }
                continue;
            }
            c = (unsigned char)(x == 'n' ? '\n' : x == 't' ? '\t' : x == 'r' ? '\r' : x == 'b' ? '\b' : x == 'f' ? '\f' : x);
        }
        if (n + 2 > cap) { cap *= 2; char *nb = realloc(b, cap); if (!nb) { free(b); return NULL; } b = nb; }
        b[n++] = (char)c;
    }
    if (!b || j->p >= j->e) { free(b); return NULL; }
    j->p++;
    b[n] = 0;
    return b;
}

static void j_skip(Json *j) {                                           /* any value */
    j_ws(j);
    if (j->p >= j->e) return;
    if (*j->p == '"') { free(j_string(j)); return; }
    if (*j->p == '{' || *j->p == '[') {
        int depth = 0;
        while (j->p < j->e) {
            char c = *j->p;
            if (c == '"') { free(j_string(j)); continue; }
            j->p++;
            if (c == '{' || c == '[') depth++;
            else if ((c == '}' || c == ']') && --depth == 0) return;
        }
        return;
    }
    while (j->p < j->e && *j->p != ',' && *j->p != '}' && *j->p != ']') j->p++;
}

static bool url_like(const char *spec) {
    if (spec[0] == '/' || !strncmp(spec, "./", 2) || !strncmp(spec, "../", 3)) return true;
    const char *colon = strchr(spec, ':');                              /* a scheme: letters, digits, + - . before the colon */
    if (!colon || colon == spec) return false;
    for (const char *q = spec; q < colon; q++)
        if (!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (q > spec && ((*q >= '0' && *q <= '9') || *q == '+' || *q == '-' || *q == '.')))) return false;
    return true;
}

/* an absolute URL for spec against base (malloc'd), NULL when it is not one */
static char *resolve_url(BrScript *s, const char *base, const char *spec) {
    char *r = web_url_resolve(s->doc, base, spec);
    if (!r) return NULL;
    char *out = strdup(r);
    web_free(s->doc, r);
    return out;
}

static void map_add(BrScript *s, const char *scope, const char *key, const char *addr) {
    const char *base = web_doc_base_url(s->doc);
    char *k = url_like(key) ? resolve_url(s, base, key) : strdup(key);
    char *a = resolve_url(s, base, addr);
    if (!k || !a || (key[strlen(key) - 1] == '/' && a[strlen(a) - 1] != '/')) { free(k); free(a); return; }   /* (HTML: a prefix maps to a prefix) */
    for (int i = 0; i < s->nimap; i++)                                  /* an earlier map wins (HTML: merging import maps) */
        if (!strcmp(s->imap[i].key, k) && ((!scope && !s->imap[i].scope) || (scope && s->imap[i].scope && !strcmp(scope, s->imap[i].scope)))) { free(k); free(a); return; }
    BrsMapEntry *ne = realloc(s->imap, (size_t)(s->nimap + 1) * sizeof *ne);
    if (!ne) { free(k); free(a); return; }
    s->imap = ne;
    s->imap[s->nimap].scope = scope ? strdup(scope) : NULL;
    s->imap[s->nimap].key = k;
    s->imap[s->nimap].addr = a;
    s->nimap++;
}

/* {"spec": "address", ...} of one scope (NULL: the top-level imports) */
static void read_specifier_map(BrScript *s, Json *j, const char *scope) {
    j_ws(j);
    if (j->p >= j->e || *j->p != '{') { j_skip(j); return; }
    j->p++;
    for (;;) {
        j_ws(j);
        if (j->p < j->e && *j->p == '}') { j->p++; return; }
        char *key = j_string(j);
        j_ws(j);
        if (!key || j->p >= j->e || *j->p != ':') { free(key); return; }
        j->p++;
        j_ws(j);
        if (j->p < j->e && *j->p == '"') {
            char *addr = j_string(j);
            if (addr && *key) map_add(s, scope, key, addr);
            free(addr);
        } else j_skip(j);
        free(key);
        j_ws(j);
        if (j->p < j->e && *j->p == ',') j->p++;
        else { if (j->p < j->e && *j->p == '}') j->p++; return; }
    }
}

static void read_import_map(BrScript *s, const char *text, size_t len) {
    Json j = { text, text + len };
    j_ws(&j);
    if (j.p >= j.e || *j.p != '{') { brs_log(s, 1, "An import map that is not a JSON object was ignored"); return; }
    j.p++;
    for (;;) {
        j_ws(&j);
        if (j.p < j.e && *j.p == '}') return;
        char *key = j_string(&j);
        j_ws(&j);
        if (!key || j.p >= j.e || *j.p != ':') { free(key); brs_log(s, 1, "An import map that is not valid JSON was read up to its error"); return; }
        j.p++;
        if (!strcmp(key, "imports")) read_specifier_map(s, &j, NULL);
        else if (!strcmp(key, "scopes")) {
            j_ws(&j);
            if (j.p < j.e && *j.p == '{') {
                j.p++;
                for (;;) {
                    j_ws(&j);
                    if (j.p < j.e && *j.p == '}') { j.p++; break; }
                    char *scope = j_string(&j);
                    j_ws(&j);
                    if (!scope || j.p >= j.e || *j.p != ':') { free(scope); return; }
                    j.p++;
                    char *abs = resolve_url(s, web_doc_base_url(s->doc), scope);
                    if (abs) read_specifier_map(s, &j, abs);
                    else j_skip(&j);
                    free(abs);
                    free(scope);
                    j_ws(&j);
                    if (j.p < j.e && *j.p == ',') j.p++;
                }
            } else j_skip(&j);
        } else j_skip(&j);
        free(key);
        j_ws(&j);
        if (j.p < j.e && *j.p == ',') j.p++;
        else return;
    }
}

static void read_import_maps(BrScript *s) {
    if (s->imap_read || !s->doc) return;
    s->imap_read = true;
    int n = 0, err = 0;
    WebNode **v = web_query_selector_all(web_doc_root(s->doc), "script[type=importmap]", &n, &err);
    for (int i = 0; i < n; i++) {
        size_t len = 0;
        char *t = web_node_text_content(v[i], &len);
        if (t) { read_import_map(s, t, len); web_free(s->doc, t); }
    }
    if (v) web_free(s->doc, v);
}

/* the entry for spec among those of one scope: an exact key, or the longest key that ends with "/" and starts spec */
static char *map_match(BrScript *s, const char *scope, const char *spec) {
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < s->nimap; i++) {
        BrsMapEntry *e = &s->imap[i];
        if ((scope == NULL) != (e->scope == NULL) || (scope && strcmp(scope, e->scope))) continue;
        size_t kl = strlen(e->key);
        if (!strcmp(e->key, spec)) { best = i; best_len = (size_t)-1; break; }
        if (kl && e->key[kl - 1] == '/' && !strncmp(spec, e->key, kl) && kl > best_len) { best = i; best_len = kl; }
    }
    if (best < 0) return NULL;
    BrsMapEntry *e = &s->imap[best];
    if (best_len == (size_t)-1) return strdup(e->addr);
    const char *rest = spec + strlen(e->key);
    size_t al = strlen(e->addr), rl = strlen(rest);
    char *out = malloc(al + rl + 1);
    if (out) { memcpy(out, e->addr, al); memcpy(out + al, rest, rl + 1); }
    return out;
}

/* HTML 8.1.5.3 "resolve a module specifier": an absolute URL (malloc'd), or NULL with why in s->hook_err */
static char *resolve_specifier(BrScript *s, const char *spec, const char *referrer) {
    read_import_maps(s);
    char base[BR_MAX_URL];
    const char *mark = strstr(referrer, INLINE_MARK);
    if (!referrer[0] || mark || br_url_kind(referrer) == BR_URL_NONE || br_url_kind(referrer) == BR_URL_OTHER)   /* inline, or no URL */
        snprintf(base, sizeof base, "%s", web_doc_base_url(s->doc));
    else snprintf(base, sizeof base, "%s", referrer);
    char *as_url = url_like(spec) ? resolve_url(s, base, spec) : NULL;
    const char *normal = as_url ? as_url : spec;
    char *best = NULL;
    size_t best_len = 0;
    for (int i = 0; i < s->nimap; i++) {                                 /* the most specific scope that covers the referrer first */
        const char *sc = s->imap[i].scope;
        if (!sc) continue;
        size_t sl = strlen(sc);
        if (sl <= best_len || strncmp(base, sc, sl) || (sc[sl - 1] != '/' && strlen(base) != sl)) continue;
        char *m = map_match(s, sc, normal);
        if (m) { free(best); best = m; best_len = sl; }
    }
    if (!best) best = map_match(s, NULL, normal);
    if (best) { free(as_url); return best; }
    if (as_url) return as_url;
    snprintf(s->hook_err, sizeof s->hook_err, "the bare specifier \"%.200s\" is not in an import map (a module is named by a URL, or \"/\", \"./\", \"../\")", spec);
    return NULL;
}

/* ---------------------------------------------------------------- the scan: what a module imports */

static bool ident_char(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' || c >= 0x80; }

/* a string literal at *pp (quote q): its value when it is short and plain enough to be a specifier */
static bool read_string(const char **pp, const char *e, char *out, size_t cap) {
    const char *p = *pp;
    char q = *p++;
    size_t n = 0;
    bool ok = true;
    while (p < e && *p != q && *p != '\n') {
        char c = *p++;
        if (c == '\\' && p < e) c = *p++;
        if (n + 1 < cap) out[n++] = c;
        else ok = false;
    }
    if (p < e && *p == q) p++;
    else ok = false;
    out[n] = 0;
    *pp = p;
    return ok;
}

static const char *skip_template(const char *p, const char *e, int nest);

/* past the end of a ${ ... } inside a template literal (templates nested more than 64 deep end the scan: a page cannot make the C
 * stack deep through it) */
static const char *skip_code_braces(const char *p, const char *e, int nest) {
    int depth = 1;
    char tmp[8];
    if (nest > 64) return e;
    while (p < e && depth > 0) {
        char c = *p;
        if (c == '"' || c == '\'') { read_string(&p, e, tmp, sizeof tmp); continue; }
        if (c == '`') { p = skip_template(p + 1, e, nest + 1); continue; }
        if (c == '/' && p + 1 < e && p[1] == '/') { while (p < e && *p != '\n') p++; continue; }
        if (c == '/' && p + 1 < e && p[1] == '*') { p += 2; while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) p++; p = p + 2 < e ? p + 2 : e; continue; }
        if (c == '{') depth++;
        else if (c == '}') depth--;
        p++;
    }
    return p;
}

/* past the closing backtick of a template literal that starts after its opening one */
static const char *skip_template(const char *p, const char *e, int nest) {
    while (p < e) {
        char c = *p++;
        if (c == '\\' && p < e) { p++; continue; }
        if (c == '`') return p;
        if (c == '$' && p < e && *p == '{') p = skip_code_braces(p + 1, e, nest + 1);
    }
    return p;
}

/* calls found(spec) for every specifier the module imports statically, and for import("literal") */
static void scan_source(const char *src, size_t len, void (*found)(void *u, const char *spec), void *u) {
    const char *p = src, *e = src + len;
    enum { T_NONE, T_IDENT, T_VALUE, T_PUNCT } prev = T_NONE;            /* what came before: decides between a regex and a division */
    char word[16] = "";
    bool want_spec = false;                                              /* after `import` or `from`: a string here is a specifier */
    bool want_paren = false, paren_spec = false;                         /* after `import`: `(` starts import("...") */
    char spec[1024];
    while (p < e) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { p++; continue; }
        if (c == '/' && p + 1 < e && p[1] == '/') { while (p < e && *p != '\n') p++; continue; }
        if (c == '/' && p + 1 < e && p[1] == '*') { p += 2; while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) p++; p = p + 2 < e ? p + 2 : e; continue; }
        if (c == '"' || c == '\'') {
            bool ok = read_string(&p, e, spec, sizeof spec);
            if (ok && (want_spec || paren_spec) && spec[0]) found(u, spec);
            want_spec = want_paren = paren_spec = false;
            prev = T_VALUE;
            continue;
        }
        if (c == '`') { p = skip_template(p + 1, e, 0); prev = T_VALUE; want_spec = want_paren = paren_spec = false; continue; }
        if (ident_char(c) && !(c >= '0' && c <= '9')) {
            const char *b = p;
            while (p < e && ident_char((unsigned char)*p)) p++;
            size_t n = (size_t)(p - b);
            snprintf(word, sizeof word, "%.*s", (int)(n < sizeof word ? n : sizeof word - 1), b);
            bool member = b > src && b[-1] == '.' && !(b > src + 2 && b[-2] == '.' && b[-3] == '.');   /* x.import, but not ...import */
            want_paren = paren_spec = false;
            if (!member && n == 6 && !memcmp(b, "import", 6)) { want_spec = true; want_paren = true; }
            else want_spec = !member && n == 4 && !memcmp(b, "from", 4);
            prev = T_IDENT;
            continue;
        }
        if (c >= '0' && c <= '9') {
            while (p < e && (ident_char((unsigned char)*p) || *p == '.')) p++;
            prev = T_VALUE;
            want_spec = want_paren = paren_spec = false;
            continue;
        }
        if (c == '/') {                                                  /* a regular expression where a value may start */
            static const char *const kw[] = { "return", "typeof", "instanceof", "in", "of", "new", "delete", "void", "throw", "case", "do", "else", "yield", "await", NULL };
            bool regex = prev == T_NONE || prev == T_PUNCT;
            if (prev == T_IDENT) for (int i = 0; kw[i]; i++) if (!strcmp(word, kw[i])) regex = true;
            p++;
            if (regex) {
                bool cls = false;
                while (p < e && *p != '\n') {
                    char d = *p++;
                    if (d == '\\' && p < e) { p++; continue; }
                    if (d == '[') cls = true;
                    else if (d == ']') cls = false;
                    else if (d == '/' && !cls) break;
                }
                while (p < e && ident_char((unsigned char)*p)) p++;
                prev = T_VALUE;
            } else prev = T_PUNCT;
            want_spec = want_paren = paren_spec = false;
            continue;
        }
        p++;
        paren_spec = want_paren && c == '(';                             /* import( "..." */
        want_spec = want_paren = false;
        prev = c == ')' || c == ']' || c == '}' ? T_VALUE : T_PUNCT;
    }
}

typedef struct { BrScript *s; const char *base; } ScanCtx;

static void found_spec(void *u, const char *spec) {
    ScanCtx *x = u;
    char *url = resolve_specifier(x->s, spec, x->base);
    if (url) want(x->s, url);                                            /* a bare one nobody mapped: the link says so later */
    free(url);
}

static void scan(BrScript *s, BrsMod *m) {
    ScanCtx x = { s, m->url };
    scan_source(m->src, m->len, found_spec, &x);
}

/* ---------------------------------------------------------------- the hooks Kosuzu calls */

char *brs_module_hook(JSContext *ctx, const char *spec, const char *referrer, size_t *len, char **resolved, const char **error, void *opaque) {
    (void)ctx;
    BrScript *s = opaque;
    if (!s || !s->doc) { *error = "the page is gone"; return NULL; }
    BrsMod *m = NULL;
    if (!strncmp(referrer, BOOT_PREFIX, strlen(BOOT_PREFIX))) m = find_mod(s, spec);      /* the bootstrap names a module by its name */
    if (!m) {
        char *url = resolve_specifier(s, spec, referrer);
        if (!url) { *error = s->hook_err; return NULL; }
        m = want(s, url);
        free(url);
    }
    if (!m) { *error = "this page asked for too many modules"; return NULL; }
    if (m->state == 0 && !s->in_graph) {                                 /* import() of something not fetched: wait for it here */
        int mi = (int)(m - s->mods);                                     /* (the scan of what arrives may move the array) */
        uint64_t t0 = brs_mono_ms();
        BrResult r;
        size_t n = 0;
        char *h = NULL;
        uint8_t *d = core_fetch_now(s->c, s->p, m->fetch_id, BRS_IMPORT_WAIT_MS, &r, &n, &h);
        module_answer(s, m, 0, d, n, &r, h);
        free(h);
        free(d);
        m = &s->mods[mi];
        if (s->deadline) s->deadline += brs_mono_ms() - t0;              /* the wait is not the script's time */
    }
    if (m->state == 0) { s->graph_missing = true; *error = "it is on its way"; return NULL; }
    if (m->state == 2) {
        snprintf(s->hook_err, sizeof s->hook_err, "%s: %s", m->url, m->error ? m->error : "it could not be fetched");
        *error = s->hook_err;
        return NULL;
    }
    *resolved = m->url;
    *len = m->len;
    return m->src;
}

void brs_import_meta_hook(JSContext *ctx, JSValue meta, const char *name, void *opaque) {
    BrScript *s = opaque;
    char url[BR_MAX_URL];
    const char *mark = strstr(name, INLINE_MARK);
    if (mark && s && s->doc) snprintf(url, sizeof url, "%s", web_doc_base_url(s->doc));   /* an inline module: the document's base URL */
    else snprintf(url, sizeof url, "%s", name);
    js_set_str(ctx, meta, "url", js_string(ctx, url, (size_t)-1));
}

/* ---------------------------------------------------------------- the module scripts of the page */

static BrsModJob *add_job(BrScript *s, const char *name, WebNode *el, bool async, bool external) {
    if (s->njobs == s->cap_jobs) {
        int nc = s->cap_jobs ? s->cap_jobs * 2 : 8;
        BrsModJob *nj = realloc(s->jobs, (size_t)nc * sizeof *nj);
        if (!nj) return NULL;
        s->jobs = nj;
        s->cap_jobs = nc;
    }
    BrsModJob *j = &s->jobs[s->njobs];
    memset(j, 0, sizeof *j);
    j->name = strdup(name);
    if (!j->name) return NULL;
    j->el = el;
    j->async = async;
    j->external = external;
    s->njobs++;
    return j;
}

static bool fetching(BrScript *s) {
    for (int i = 0; i < s->nmods; i++) if (s->mods[i].state == 0) return true;
    return false;
}

/* links and runs one module script's graph (job k: the jobs may grow while it runs, so it is found again by its index); false
 * when something it needs is still on its way */
static bool attempt(BrScript *s, int k) {
    BrsModJob *j = &s->jobs[k];
    BrsMod *root = find_mod(s, j->name);
    if (!root || root->state == 0) return false;
    if (root->state == 2) {                                              /* the script itself could not be had */
        char line[700];
        snprintf(line, sizeof line, "The module %.300s was not run: %.300s", j->name, root->error ? root->error : "it could not be fetched");
        brs_log(s, 2, line);
        j->done = true;
        if (j->el) brs_event(s, j->el, "error", false, false);
        return true;
    }
    char boot_name[64], *boot = malloc(strlen(j->name) * 2 + 32);
    if (!boot) return false;
    char *o = boot + sprintf(boot, "import \"");
    for (const char *q = j->name; *q; q++) { if (*q == '"' || *q == '\\') *o++ = '\\'; *o++ = *q == '\n' ? ' ' : *q; }
    strcpy(o, "\";");
    snprintf(boot_name, sizeof boot_name, BOOT_PREFIX "%d", ++s->boots);
    s->in_graph = true;
    s->graph_missing = false;
    int mark = brs_enter(s);
    JSValue r = js_eval(s->ctx, boot, strlen(boot), boot_name, JS_EVAL_MODULE);
    bool missing = s->graph_missing;
    if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
    else if (missing) js_promise_set_handled(s->ctx, r);                  /* the attempt is made again: its failure is not the page's */
    s->in_graph = false;
    brs_leave(s, mark);
    free(boot);
    j = &s->jobs[k];
    j->attempts++;
    if (missing && j->attempts < 64) return false;
    if (missing) brs_log(s, 2, "A module script was given up: what it imports kept asking for more than the browser could fetch");
    j->done = true;
    if (j->el && j->external && brs_usable(s)) brs_event(s, j->el, "load", false, false);
    return true;
}

static void release_lifecycle(BrScript *s) {
    for (int i = 0; i < s->njobs; i++) if (!s->jobs[i].done && !s->jobs[i].async) return;
    if (s->dcl_waiting) { s->dcl_waiting = false; brs_fire_lifecycle(s, WEB_EVENT_DOMCONTENTLOADED); }
    if (s->load_waiting && !s->dcl_waiting) {
        for (int i = 0; i < s->njobs; i++) if (!s->jobs[i].done) return;  /* load waits for the async ones as well */
        s->load_waiting = false;
        brs_fire_lifecycle(s, WEB_EVENT_LOAD);
    }
}

static void run_jobs(BrScript *s) {
    static int running;                                                  /* (attempt runs scripts, whose end calls this again) */
    if (!brs_usable(s) || s->c->script_depth > 0 || running) return;   /* (from inside a script: when it returns, brs_leave) */
    running = 1;
    if (s->dcl_seen)                                                     /* every parser-inserted one is known now: document order */
        for (int a = 1; a < s->njobs; a++)
            for (int b = a; b > 0 && s->jobs[b].el && s->jobs[b - 1].el && web_node_compare_position(s->jobs[b].el, s->jobs[b - 1].el) < 0; b--) {
                BrsModJob t = s->jobs[b];
                s->jobs[b] = s->jobs[b - 1];
                s->jobs[b - 1] = t;
            }
    bool busy = fetching(s);
    for (int i = 0; i < s->njobs && brs_usable(s); i++) {                /* async ones whenever their graph is here */
        if (!s->jobs[i].done && s->jobs[i].async && !busy) { attempt(s, i); busy = fetching(s); }
    }
    for (int i = 0; i < s->njobs && brs_usable(s); i++) {                /* the others in order, once the document is parsed */
        if (s->jobs[i].done || s->jobs[i].async) continue;
        if (!s->dcl_seen || busy || !attempt(s, i)) break;
        busy = fetching(s);
        i = -1;                                                          /* (attempt may have run code that added jobs) */
    }
    running = 0;
    if (brs_usable(s)) release_lifecycle(s);
}

void brs_modules_run(BrScript *s) { if (s->njobs) run_jobs(s); }

void brs_module_script(BrScript *s, WebNode *el, const char *source, size_t len, bool inline_text) {
    char name[BR_MAX_URL + 40];
    const char *src = web_element_get_attr(el, "src");
    char *abs = !inline_text && src ? web_doc_resolve_url(s->doc, src) : NULL;
    if (abs) { snprintf(name, sizeof name, "%s", abs); web_free(s->doc, abs); }
    else {
        char base[BR_MAX_URL];
        const char *frag;
        br_url_split_fragment(web_doc_url(s->doc), base, sizeof base, &frag);
        snprintf(name, sizeof name, "%s" INLINE_MARK "%d", base, ++s->inline_modules);
    }
    BrsMod *m = find_mod(s, name);
    if (!m) {
        m = add_mod(s, name);
        if (!m) { brs_log(s, 2, "A module script was not run: the page has too many modules"); return; }
        arrived(s, m, 0, source, len, NULL);
    }
    if (!add_job(s, name, el, web_element_get_attr(el, "async") != NULL, !inline_text)) return;
    run_jobs(s);
}

bool brs_module_inserted(BrScript *s, WebNode *el, const char *url, const char *text, size_t len) {
    if (url) {                                                           /* a script inserted it: it runs as an async one */
        BrsMod *m = want(s, url);
        if (!m || !add_job(s, url, el, true, true)) return false;
        run_jobs(s);
        return true;
    }
    char base[BR_MAX_URL], name[BR_MAX_URL + 40];
    const char *frag;
    br_url_split_fragment(web_doc_url(s->doc), base, sizeof base, &frag);
    snprintf(name, sizeof name, "%s" INLINE_MARK "%d", base, ++s->inline_modules);
    BrsMod *m = add_mod(s, name);
    if (!m) return false;
    arrived(s, m, 0, text, len, NULL);
    if (!add_job(s, name, el, true, false)) return false;
    return true;                                                         /* (run when the inserting script has returned: brs_leave) */
}

bool brs_modules_hold(BrScript *s, int event) {
    if (event == WEB_EVENT_DOMCONTENTLOADED) {
        s->dcl_seen = true;
        bool pending = false;
        for (int i = 0; i < s->njobs; i++) if (!s->jobs[i].done && !s->jobs[i].async) pending = true;
        if (!pending) return false;
        s->dcl_waiting = true;
        run_jobs(s);
        return true;                                                     /* (run_jobs fired it if the scripts are done already) */
    }
    if (event == WEB_EVENT_LOAD) {
        bool pending = s->dcl_waiting;
        for (int i = 0; i < s->njobs; i++) if (!s->jobs[i].done) pending = true;
        if (!pending) return false;
        s->load_waiting = true;
        return true;
    }
    return false;
}

void brs_modules_free(BrScript *s) {
    for (int i = 0; i < s->nmods; i++) { free(s->mods[i].url); free(s->mods[i].src); free(s->mods[i].error); }
    free(s->mods);
    for (int i = 0; i < s->njobs; i++) free(s->jobs[i].name);
    free(s->jobs);
    for (int i = 0; i < s->nimap; i++) { free(s->imap[i].scope); free(s->imap[i].key); free(s->imap[i].addr); }
    free(s->imap);
    s->mods = NULL;
    s->jobs = NULL;
    s->imap = NULL;
    s->nmods = s->njobs = s->nimap = 0;
}
