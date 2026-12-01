/*
 * A page's requests: fetch() and XMLHttpRequest (their interfaces are in dom_prelude.h), as the WHATWG Fetch standard's main
 * fetch, run on the loader's threads (loader.c) and answered through brc_pump, so that a request never blocks the page.
 *
 *   - when it starts: the URL resolved against the document; http, https and data: only; the method normalised, CONNECT, TRACE
 *     and TRACK refused; mode "same-origin" refuses other origins, mode "no-cors" allows only GET, HEAD and POST with
 *     CORS-safelisted headers there and gives the page an opaque response; credentials "omit", "same-origin" (the default) and
 *     "include" decide whether cookies go and come (the loader's jar, RFC 6265)
 *   - a cross-origin request in mode "cors" that is not simple (a method other than GET, HEAD, POST, or a header that is not
 *     CORS-safelisted) is preceded by a CORS preflight: OPTIONS with Origin, Access-Control-Request-Method and -Headers, and the
 *     request goes only when the answer allows the origin, the method and the headers (Fetch 4.8, 4.9)
 *   - the answer to a cross-origin request in mode "cors" must carry Access-Control-Allow-Origin naming this origin (or "*" without
 *     credentials; with credentials also Access-Control-Allow-Credentials: true), or the page gets a network error, and the log
 *     says why
 *   - the page sees the headers it may: never Set-Cookie; of a CORS answer only the CORS-safelisted response headers and those
 *     Access-Control-Expose-Headers names
 *   - redirects (libhttp follows them; Fetch 4.4): a request that started at this origin and was led to another is judged by where
 *     it ended: mode same-origin fails, no-cors gets an opaque response, cors needs that origin's permission as above; with
 *     credentials "same-origin" the hops to another origin carry no cookies, and SameSite is judged at every hop (loader.c)
 * Not done: the CORS preflight cache (every such request makes its own preflight), the CORS check at each hop of a cross-origin
 * request (the final answer is checked) and the "null" Origin a tainted redirect would send, Range and the other request-header
 * subtleties, streaming bodies (a page gets the whole body at once).
 */
#include "scriptint.h"
#include "urls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool safe_method(const char *m) { return !strcmp(m, "GET") || !strcmp(m, "HEAD") || !strcmp(m, "POST"); }

/* a byte the Fetch standard calls a CORS-unsafe request-header byte */
static bool unsafe_byte(unsigned char c) {
    return (c < 0x20 && c != '\t') || c == '"' || c == '(' || c == ')' || c == ':' || c == '<' || c == '>' || c == '?' || c == '@' || c == '[' ||
           c == '\\' || c == ']' || c == '{' || c == '}' || c == 0x7F;
}

/* Fetch 2.2.2, CORS-safelisted request-header */
static bool safelisted_header(const char *name, const char *value) {
    if (strlen(value) > 128) return false;
    if (!strcasecmp(name, "accept")) {
        for (const unsigned char *p = (const unsigned char *)value; *p; p++) if (unsafe_byte(*p)) return false;
        return true;
    }
    if (!strcasecmp(name, "accept-language") || !strcasecmp(name, "content-language")) {
        for (const unsigned char *p = (const unsigned char *)value; *p; p++)
            if (!(isalnum(*p) || *p == ' ' || *p == '*' || *p == ',' || *p == '-' || *p == '.' || *p == ';' || *p == '=')) return false;
        return true;
    }
    if (!strcasecmp(name, "content-type")) {
        for (const unsigned char *p = (const unsigned char *)value; *p; p++) if (unsafe_byte(*p)) return false;
        char essence[64];
        size_t n = strcspn(value, ";");
        while (n && (value[n - 1] == ' ' || value[n - 1] == '\t')) n--;
        const char *v = value;
        while (n && (*v == ' ' || *v == '\t')) { v++; n--; }
        if (n >= sizeof essence) return false;
        for (size_t i = 0; i < n; i++) essence[i] = (char)tolower((unsigned char)v[i]);
        essence[n] = 0;
        return !strcmp(essence, "application/x-www-form-urlencoded") || !strcmp(essence, "multipart/form-data") || !strcmp(essence, "text/plain");
    }
    return false;
}

/* the value of a field in "name: value\n" lines (several of the same name joined by ", "); false when absent */
static bool field(const char *h, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name), o = 0;
    bool found = false;
    out[0] = 0;
    for (const char *p = h; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > nl && !strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            size_t vl = len - nl - 1;
            while (vl && (*v == ' ' || *v == '\t')) { v++; vl--; }
            while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r')) vl--;
            o += (size_t)snprintf(out + o, cap > o ? cap - o : 0, "%s%.*s", found ? ", " : "", (int)vl, v);
            if (o >= cap) o = cap - 1;
            found = true;
        }
        p = e ? e + 1 : NULL;
    }
    return found;
}

/* a token in a comma-separated list (case-insensitive when ci) */
static bool in_list(const char *list, const char *tok, bool ci) {
    size_t tl = strlen(tok);
    for (const char *p = list; *p;) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        size_t n = strcspn(p, ",");
        size_t m = n;
        while (m && (p[m - 1] == ' ' || p[m - 1] == '\t')) m--;
        if (m == tl && (ci ? !strncasecmp(p, tok, tl) : !strncmp(p, tok, tl))) return true;
        p += n;
    }
    return false;
}

/* Fetch 4.9, CORS check */
static bool cors_check(const char *h, const char *origin, bool creds, char *why, size_t cap) {
    char v[600];
    if (!field(h, "access-control-allow-origin", v, sizeof v)) { snprintf(why, cap, "the answer has no Access-Control-Allow-Origin header"); return false; }
    if (!creds && !strcmp(v, "*")) return true;
    if (strcmp(v, origin)) {
        snprintf(why, cap, "Access-Control-Allow-Origin is \"%.200s\"%s, not this page's origin %s", v, creds && !strcmp(v, "*") ? " (a wildcard does not allow credentials)" : "", origin);
        return false;
    }
    if (!creds) return true;
    if (!field(h, "access-control-allow-credentials", v, sizeof v) || strcmp(v, "true")) {
        snprintf(why, cap, "the request carries credentials and the answer has no Access-Control-Allow-Credentials: true");
        return false;
    }
    return true;
}

/* Fetch 4.8 step 7: the preflight's answer allows the method and every header that is not safelisted */
static bool preflight_check(const BrsNet *n, const BrResult *r, const char *h, const char *origin, char *why, size_t cap) {
    if (r->error) { snprintf(why, cap, "the CORS preflight failed: %s", r->error_text); return false; }
    if (r->status < 200 || r->status > 299) { snprintf(why, cap, "the CORS preflight was answered with status %d", r->status); return false; }
    if (!cors_check(h, origin, n->cookies, why, cap)) return false;
    char methods[600], heads[2000];
    field(h, "access-control-allow-methods", methods, sizeof methods);
    if (!safe_method(n->method) && !in_list(methods, n->method, false) && (n->cookies || !in_list(methods, "*", false))) {
        snprintf(why, cap, "the CORS preflight does not allow the method %s (Access-Control-Allow-Methods: %.200s)", n->method, methods);
        return false;
    }
    field(h, "access-control-allow-headers", heads, sizeof heads);
    for (const char *p = n->unsafe; p && *p;) {
        size_t len = strcspn(p, ",");
        char name[128];
        snprintf(name, sizeof name, "%.*s", (int)(len < sizeof name ? len : sizeof name - 1), p);
        if (!in_list(heads, name, true) && (n->cookies || !in_list(heads, "*", false))) {
            snprintf(why, cap, "the CORS preflight does not allow the header %s (Access-Control-Allow-Headers: %.200s)", name, heads);
            return false;
        }
        p += len;
        if (*p == ',') p++;
    }
    return true;
}

/* the response headers the page may see (Fetch: forbidden response-header names, CORS-safelisted response-header names) */
static char *exposed(const char *h, bool cors, bool creds) {
    static const char *const safe[] = { "cache-control", "content-language", "content-length", "content-type", "expires", "last-modified", "pragma" };
    char expose[2000] = "";
    if (cors) field(h, "access-control-expose-headers", expose, sizeof expose);
    bool all = cors && !creds && in_list(expose, "*", false);
    size_t cap = (h ? strlen(h) : 0) + 1, o = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    out[0] = 0;
    for (const char *p = h; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) + 1 : strlen(p);
        size_t nl = strcspn(p, ":");
        char name[128];
        snprintf(name, sizeof name, "%.*s", (int)(nl < sizeof name ? nl : sizeof name - 1), p);
        for (char *q = name; *q; q++) *q = (char)tolower((unsigned char)*q);
        bool keep = strcmp(name, "set-cookie") && strcmp(name, "set-cookie2");
        if (keep && cors) {
            bool listed = false;
            for (size_t i = 0; i < sizeof safe / sizeof safe[0]; i++) if (!strcmp(name, safe[i])) listed = true;
            keep = listed || all || in_list(expose, name, true);
        }
        if (keep) { memcpy(out + o, p, len); o += len; out[o] = 0; }
        p = e ? e + 1 : NULL;
    }
    return out;
}

/* ---------------------------------------------------------------- the records */

static void net_free(BrsNet *n) {
    free(n->url);
    free(n->method);
    free(n->headers);
    free(n->body);
    free(n->unsafe);
}

static void net_drop(BrScript *s, int i) {
    net_free(&s->net[i]);
    s->net[i] = s->net[--s->nnet];
}

static bool net_send(BrScript *s, BrsNet *n, bool preflight) {
    BrRequest rq;
    memset(&rq, 0, sizeof rq);
    rq.site = web_doc_url(s->doc);                                   /* SameSite: every hop against the page's site */
    rq.keep_headers = true;
    char pre[1500];
    if (preflight) {
        snprintf(pre, sizeof pre, "Access-Control-Request-Method: %s\r\n%s%s%s", n->method, n->unsafe[0] ? "Access-Control-Request-Headers: " : "", n->unsafe,
                 n->unsafe[0] ? "\r\n" : "");
        rq.method = "OPTIONS";
        rq.headers = pre;
        rq.origin = s->origin;                                       /* a preflight never carries credentials */
    } else {
        rq.method = n->method;
        rq.headers = n->headers;
        rq.body = n->body;
        rq.body_len = n->body_len;
        rq.cookies = n->cookies;
        if (n->credentials == 1) rq.cookie_origin = s->origin;     /* "same-origin": a redirect to another origin goes on without them */
        if (n->mode == 0) rq.cors_origin = s->origin;              /* mode cors: a hop to another origin says where it comes from */
        if (n->cors || n->opaque || (strcmp(n->method, "GET") && strcmp(n->method, "HEAD"))) rq.origin = s->origin;   /* Fetch 4.1 step 12 */
    }
    n->preflight = preflight;
    n->id = brl_start_req(s->c->loader, n->url, BR_F_FETCH, s->p->gen, BR_MAX_DOC_BYTES, &rq);
    return n->id != 0;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

uint32_t brs_net_start(BrScript *s, const char *method, const char *url, const char *headers, const void *body, size_t len, int mode,
                       int credentials, char *err, size_t cap) {
    err[0] = 0;
    if (s->nnet >= BRS_NET_MAX) { snprintf(err, cap, "the page has %d requests in flight already", BRS_NET_MAX); return 0; }
    char *abs = web_doc_resolve_url(s->doc, url);
    if (!abs) { snprintf(err, cap, "\"%.200s\" is not a URL", url); return 0; }
    BrUrlKind k = br_url_kind(abs);
    if (k != BR_URL_HTTP && k != BR_URL_HTTPS && k != BR_URL_DATA) {
        snprintf(err, cap, "the URL scheme of %.200s is not supported (http, https and data: are)", abs);
        web_free(s->doc, abs);
        return 0;
    }
    char m[32];                                                      /* Fetch 2.2.1: normalise the six methods, refuse the forbidden ones */
    size_t ml = strlen(method);
    if (!ml || ml >= sizeof m) { snprintf(err, cap, "\"%.40s\" is not a method", method); web_free(s->doc, abs); return 0; }
    for (size_t i = 0; i <= ml; i++) m[i] = method[i];
    static const char *const norm[] = { "DELETE", "GET", "HEAD", "OPTIONS", "POST", "PUT" };
    for (size_t i = 0; i < sizeof norm / sizeof norm[0]; i++) if (!strcasecmp(m, norm[i])) strcpy(m, norm[i]);
    if (!strcasecmp(m, "CONNECT") || !strcasecmp(m, "TRACE") || !strcasecmp(m, "TRACK")) {
        snprintf(err, cap, "the method %s is forbidden", m);
        web_free(s->doc, abs);
        return 0;
    }
    char target[300];
    br_origin(abs, target, sizeof target);
    bool same = k == BR_URL_DATA || (strcmp(s->origin, "null") && !strcmp(s->origin, target));
    if (!same && mode == 1) { snprintf(err, cap, "%.200s is another origin and the request's mode is same-origin", abs); web_free(s->doc, abs); return 0; }
    if (!same && mode == 2 && !safe_method(m)) { snprintf(err, cap, "a no-cors request may only GET, HEAD or POST"); web_free(s->doc, abs); return 0; }
    /* the header lines: kept (no-cors: only safelisted ones), and the names a preflight must ask for */
    size_t hl = headers ? strlen(headers) : 0;
    char *kept = malloc(hl + 1);
    const char *unsafe_names[64];
    char unsafe_buf[2048];
    int nunsafe = 0;
    size_t ub = 0, ko = 0;
    if (!kept) { web_free(s->doc, abs); snprintf(err, cap, "out of memory"); return 0; }
    kept[0] = 0;
    for (const char *p = headers; p && *p;) {
        const char *e = strstr(p, "\r\n");
        size_t len = e ? (size_t)(e - p) : strlen(p);
        const char *colon = memchr(p, ':', len);
        if (colon) {
            char name[128], value[4096];
            snprintf(name, sizeof name, "%.*s", (int)((size_t)(colon - p) < sizeof name ? (size_t)(colon - p) : sizeof name - 1), p);
            const char *v = colon + 1;
            while (*v == ' ') v++;
            snprintf(value, sizeof value, "%.*s", (int)(len - (size_t)(v - p) < sizeof value ? len - (size_t)(v - p) : sizeof value - 1), v);
            bool safe = safelisted_header(name, value);
            if (!(mode == 2 && !same && !safe)) { memcpy(kept + ko, p, len); ko += len; memcpy(kept + ko, "\r\n", 2); ko += 2; kept[ko] = 0; }
            if (!safe && !same && mode == 0 && nunsafe < 64 && ub + strlen(name) + 2 < sizeof unsafe_buf) {
                char *dst = unsafe_buf + ub;
                for (const char *q = name; *q; q++) unsafe_buf[ub++] = (char)tolower((unsigned char)*q);
                unsafe_buf[ub++] = 0;
                bool dup = false;
                for (int i = 0; i < nunsafe; i++) if (!strcmp(unsafe_names[i], dst)) dup = true;
                if (!dup) unsafe_names[nunsafe++] = dst;
            }
        }
        p = e ? e + 2 : NULL;
    }
    if (s->nnet == s->cap_net) {
        int nc = s->cap_net ? s->cap_net * 2 : 8;
        BrsNet *nn = realloc(s->net, (size_t)nc * sizeof *nn);
        if (!nn) { free(kept); web_free(s->doc, abs); snprintf(err, cap, "out of memory"); return 0; }
        s->net = nn;
        s->cap_net = nc;
    }
    BrsNet *n = &s->net[s->nnet];
    memset(n, 0, sizeof *n);
    n->url = strdup(abs);
    web_free(s->doc, abs);
    n->method = strdup(m);
    n->headers = kept;
    if (body && len) { n->body = malloc(len); if (n->body) { memcpy(n->body, body, len); n->body_len = len; } }
    qsort(unsafe_names, (size_t)nunsafe, sizeof unsafe_names[0], cmp_str);   /* Fetch: the names sorted, lower case, without spaces */
    size_t ul = 1;
    for (int i = 0; i < nunsafe; i++) ul += strlen(unsafe_names[i]) + 1;
    n->unsafe = malloc(ul);
    if (n->unsafe) {
        n->unsafe[0] = 0;
        for (int i = 0; i < nunsafe; i++) { if (i) strcat(n->unsafe, ","); strcat(n->unsafe, unsafe_names[i]); }
    }
    n->cors = !same && mode == 0;
    n->opaque = !same && mode == 2;
    n->cookies = credentials == 2 || (credentials == 1 && same);
    n->mode = mode;
    n->credentials = credentials;
    if (!n->url || !n->method || !n->unsafe || (body && len && !n->body)) { net_free(n); snprintf(err, cap, "out of memory"); return 0; }
    n->key = ++s->next_net ? s->next_net : ++s->next_net;
    bool pre = n->cors && (!safe_method(n->method) || n->unsafe[0]);
    if (!net_send(s, n, pre)) { net_free(n); snprintf(err, cap, "the browser could not start the request"); return 0; }
    s->nnet++;
    return n->key;
}

void brs_net_cancel(BrScript *s, uint32_t key) {
    for (int i = 0; i < s->nnet; i++)
        if (s->net[i].key == key) {
            brl_release(s->c->loader, s->net[i].id);
            net_drop(s, i);
            return;
        }
}

/* the answer for the page: api.netDone(key, status, statusText, url, headers, body, error, type, redirected) */
static void deliver(BrScript *s, uint32_t key, const BrResult *r, const char *headers, const uint8_t *body, size_t len, const char *error, const char *type) {
    int mark = brs_enter(s);
    JSContext *ctx = s->ctx;
    JSValue f = js_get_str(ctx, s->api, "netDone");
    JSValue a[9];
    bool opaque = type && !strcmp(type, "opaque");
    a[0] = js_number((double)key);
    a[1] = js_int(error || opaque ? 0 : r->status);
    a[2] = js_string(ctx, error || opaque ? "" : r->reason, (size_t)-1);
    a[3] = js_string(ctx, error || opaque ? "" : r->url, (size_t)-1);
    a[4] = js_string(ctx, error || opaque || !headers ? "" : headers, (size_t)-1);
    a[5] = error || opaque ? JS_NULL : js_new_array_buffer(ctx, body, body ? len : 0);
    a[6] = error ? js_string(ctx, error, (size_t)-1) : JS_NULL;
    a[7] = js_string(ctx, type ? type : "basic", (size_t)-1);
    a[8] = js_bool(!error && r->redirects > 0);
    bool bad = f == JS_EXCEPTION;
    for (int i = 1; i < 9; i++) if (a[i] == JS_EXCEPTION) bad = true;
    JSValue res = bad ? JS_EXCEPTION : js_call(ctx, f, JS_UNDEFINED, 9, a);
    if (res == JS_EXCEPTION) brs_report(s, js_take_exception(ctx));
    brs_leave(s, mark);
}

void brs_net_done(BrScript *s, uint32_t id) {
    int i = 0;
    while (i < s->nnet && s->net[i].id != id) i++;
    if (i == s->nnet) return;                                        /* cancelled meanwhile */
    BrsNet *n = &s->net[i];
    BrResult r;
    memset(&r, 0, sizeof r);
    brl_result(s->c->loader, id, &r);
    size_t len = 0;
    uint8_t *body = brl_take_data(s->c->loader, id, &len);
    char *h = brl_take_headers(s->c->loader, id);
    char why[900] = "";
    if (!brs_usable(s)) { free(body); free(h); net_drop(s, i); return; }
    if (n->preflight) {
        if (preflight_check(n, &r, h ? h : "", s->origin, why, sizeof why)) {
            free(body);
            free(h);
            body = NULL;
            h = NULL;
            len = 0;
            if (net_send(s, n, false)) return;                       /* allowed: now the request itself */
            snprintf(why, sizeof why, "the browser could not start the request");
        }
    } else if (r.error) snprintf(why, sizeof why, "%s", r.error_text);
    bool cors = n->cors, opaque = n->opaque, cookies = n->cookies;
    if (!why[0] && !cors && !opaque && r.url[0] && br_url_kind(r.url) != BR_URL_DATA) {
        char fin[300];                                               /* a same-origin request that redirects took to another origin */
        br_origin(r.url, fin, sizeof fin);
        if (strcmp(fin, s->origin)) {
            if (n->mode == 1) snprintf(why, sizeof why, "a redirect led to %s, another origin, and the request's mode is same-origin", fin);
            else if (n->mode == 2) opaque = true;                    /* no-cors: what came from there is opaque */
            else { cors = true; cookies = n->credentials == 2; }     /* cors: that origin must allow this one (its hop had cookies only with "include") */
        }
    }
    if (!why[0] && cors) cors_check(h ? h : "", s->origin, cookies, why, sizeof why);
    uint32_t key = n->key;
    char url[600], method[32];
    snprintf(url, sizeof url, "%s", n->url);
    snprintf(method, sizeof method, "%s", n->method);
    net_drop(s, i);                                                  /* before the page runs: it may start or cancel requests */
    if (why[0]) {
        char line[1600];
        snprintf(line, sizeof line, "%s %.500s from %s was refused: %s", method, url, s->origin, why);
        brs_log(s, 2, line);
        deliver(s, key, &r, NULL, NULL, 0, why, NULL);
    } else {
        char *vis = exposed(h ? h : "", cors, cookies);
        deliver(s, key, &r, vis, body, len, NULL, opaque ? "opaque" : cors ? "cors" : "basic");
        free(vis);
    }
    free(body);
    free(h);
}

void brs_net_free_all(BrScript *s) {
    for (int i = 0; i < s->nnet; i++) net_free(&s->net[i]);
    free(s->net);
    s->net = NULL;
    s->nnet = s->cap_net = 0;
}
