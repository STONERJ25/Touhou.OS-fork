/*
 * The loader: fetches pages and their subresources on worker threads so that the window stays alive, and hands the results to
 * the one thread that owns the documents (the engine wants a document used from one thread at a time).
 *
 *   BrLoader *l = brl_new();
 *   kapp_watch_fd(app, brl_wake_fd(l), on_wake, ...);                // or poll() it
 *   uint32_t id = brl_start(l, "https://example.org/", BR_F_MAIN, gen, BR_MAX_DOC_BYTES);
 *   ... in on_wake:  brl_drain(l);  BrEvent ev;  while (brl_next_event(l, &ev)) { ...brl_result / brl_take_data / brl_release... }
 *
 * Schemes: http and https (libhttp over libtls: certificates are checked against $SSL_CERT_FILE or /Hakurei/etc/ssl/cacert.pem, a
 * failure is an error with the library's own sentence and there is no way around it), file (a file, or a generated index of a
 * folder) and data. At most BR_FETCH_THREADS downloads run at once; main documents go first, then stylesheets, then the rest.
 * Every download is bounded: by size (the `max_bytes` of the request), by BR_TIMEOUT_MS of silence and by BR_DEADLINE_MS in all.
 *
 * Events: a MAIN fetch reports HEADERS (status, final URL and content type are known; the first body bytes are there or the
 * body is empty), DATA (more bytes: take them with brl_take_data and feed them to the parser as they come) and DONE. Other
 * fetches only report DONE, after which brl_take_data returns the whole body. Everything is plain data; no callback runs on a
 * worker thread outside this file.
 */
#ifndef BROWSER_LOADER_H
#define BROWSER_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "browser.h"

typedef struct BrLoader BrLoader;

typedef enum { BR_F_MAIN = 0, BR_F_STYLE, BR_F_IMAGE, BR_F_SCRIPT, BR_F_OTHER, BR_F_FETCH, BR_F_MODULE } BrFetchKind;   /* FETCH: a page's fetch() or XMLHttpRequest; MODULE: a module script (mode cors) */

/* What a request carries beyond its URL (a page's fetch and XMLHttpRequest; the browser's own requests take the defaults of
 * brl_start: GET, cookies, same-site). */
typedef struct BrRequest {
    const char *method;              /* NULL: GET */
    const char *headers;             /* "Name: value\r\n" lines (the caller has refused the forbidden names) */
    const void *body;                /* copied */
    size_t body_len;
    const char *origin;              /* sent as the Origin header when not NULL */
    const char *cors_origin;         /* a page's request in mode cors: sent as the Origin header at every request, redirects
                                      * included, whose URL is of another origin (Fetch 3.1, "append a request Origin header") */
    const char *stay_origin;         /* every request, redirects included, must go to this origin: a redirect elsewhere is not
                                      * followed (a request that needs a CORS preflight, or mode same-origin; review F5) */
    bool cookies;                    /* send the jar's cookies and keep the Set-Cookie fields of the answers (credentials) */
    const char *cookie_origin;       /* with cookies: only while the request's URL is of this origin (credentials "same-origin":
                                      * a redirect to another origin goes on without them) */
    const char *site;                /* for SameSite (RFC 6265bis): the URL of the page that asks; every request, redirects
                                      * included, is cross-site when its URL is not same-site with it. NULL: cross_site holds */
    bool cross_site;                 /* the request is cross-site ... */
    bool top_level;                  /* ... and a top-level navigation (Lax cookies go across sites when its method is GET) */
    bool keep_headers;               /* keep the final response's header fields for brl_take_headers */
} BrRequest;

/* why a fetch failed (BrResult.error); 0 is success */
enum {
    BR_E_NONE = 0, BR_E_URL, BR_E_DNS, BR_E_CONNECT, BR_E_TLS, BR_E_NOTRUST, BR_E_IO, BR_E_TIMEOUT, BR_E_PARSE, BR_E_TRUNCATED, BR_E_REDIRECTS,
    BR_E_TOO_BIG, BR_E_CANCELLED, BR_E_NOT_FOUND, BR_E_ACCESS, BR_E_NOMEM, BR_E_SCHEME, BR_E_PORT /* a port Fetch blocks (urls.h) */,
};

typedef struct BrResult {
    int status;                      /* the HTTP status (200 for files and data: URLs), 0 when none came */
    char reason[64];                 /* its reason phrase ("OK"), what a page's Response.statusText says */
    int error;                       /* BR_E_* */
    int tls_error;                   /* TLS_E_* when error is BR_E_TLS */
    char error_text[512];            /* a sentence that says exactly what went wrong */
    char url[BR_MAX_URL];            /* the final URL, after redirects */
    char content_type[160];          /* the Content-Type header, or a guess for files */
    char tls[320];                   /* "TLS 1.3, TLS_AES_128_GCM_SHA256; certificate verified" for https, else "" */
    int redirects;
    bool downgraded;                 /* a redirect led from https to http */
    bool truncated;                  /* the body was cut at the size limit */
    uint64_t bytes;                  /* body bytes received so far */
} BrResult;

typedef enum { BR_EV_HEADERS = 1, BR_EV_DATA, BR_EV_DONE } BrEventType;
typedef struct BrEvent { BrEventType type; uint32_t id; unsigned gen; BrFetchKind kind; } BrEvent;

BrLoader *brl_new(void);                            /* NULL when the wake-up pipe or memory is not to be had */
void brl_free(BrLoader *l);
int brl_wake_fd(const BrLoader *l);                 /* becomes readable when there are events; call brl_drain, then brl_next_event until false */
void brl_drain(BrLoader *l);

/* Starts a fetch (a worker thread when one is free, else it waits). Returns its id (> 0), or 0 when it cannot be started. `gen`
 * labels the page the fetch belongs to, for brl_cancel_gen. */
uint32_t brl_start(BrLoader *l, const char *url, BrFetchKind kind, unsigned gen, size_t max_bytes);
uint32_t brl_start_req(BrLoader *l, const char *url, BrFetchKind kind, unsigned gen, size_t max_bytes, const BrRequest *rq);
/* The final response's header fields, "name: value\n" each in the order they came (malloc'd; NULL when none were kept). */
char *brl_take_headers(BrLoader *l, uint32_t id);

/* The cookie jar every http(s) fetch of the loader uses (RFC 6265 in libhttp's cookie.c, behind a lock of its own: the workers
 * read and fill it while the page reads it). For document.cookie: the cookies a script may see for url ("a=1; b=2", malloc'd),
 * and a cookie a script sets (it cannot see or set HttpOnly ones). */
char *brl_cookie_get(BrLoader *l, const char *url);
void brl_cookie_set(BrLoader *l, const char *url, const char *cookie);
/* The cookie file (loader.c says the format and why): the cookies read back (bad: lines that were not cookies), written (false
 * when it could not be), and a number that moves whenever the jar changes. */
int  brl_cookies_load(BrLoader *l, const char *path, int *bad);
bool brl_cookies_save(BrLoader *l, const char *path);
uint64_t brl_cookies_changes(BrLoader *l);
void brl_cancel_gen(BrLoader *l, unsigned gen);     /* stops every fetch of that generation; they report nothing more */
bool brl_next_event(BrLoader *l, BrEvent *ev);
bool brl_result(BrLoader *l, uint32_t id, BrResult *out);       /* a copy of what is known so far */
/* Waits (on the calling thread, at most timeout_ms) until the fetch has finished; true when it has. Its events stay queued:
 * release it after taking its data so that nobody handles it twice. Only for what cannot wait for the event loop (import()). */
bool brl_wait(BrLoader *l, uint32_t id, int timeout_ms);
uint8_t *brl_take_data(BrLoader *l, uint32_t id, size_t *len);  /* the bytes that arrived since the last call (malloc'd, free it); NULL when none */
void brl_release(BrLoader *l, uint32_t id);         /* done with a fetch (after DONE; before, it is cancelled) */
int brl_active(BrLoader *l);                        /* fetches not yet released, queued or running */

/* What the loader makes of a file's name and first bytes, for tests and the page logic. */
const char *brl_guess_type(const char *path, const uint8_t *head, size_t n);

/* What the WebSocket connections (wsconn.c, on threads of their own) share with the fetches: the wake-up of the window, the lock
 * that serialises name lookups (libc's resolver cache has none), the root store, and the jar. url is an http(s) URL (a ws: URL as
 * http:, wss: as https:), site the URL of the page that asks (SameSite: RFC 6265bis 5.2). The cookies are the HTTP API's (HttpOnly
 * ones included); a request is never a top-level navigation. */
void brl_wake(BrLoader *l);
void brl_dns_lock(void);
void brl_dns_unlock(void);
struct TlsTrust;
const struct TlsTrust *brl_trust(char *err, size_t cap);           /* NULL (and err) when there is no root store */
int  brl_cookie_request(BrLoader *l, const char *url, const char *site, char *buf, size_t cap);   /* the Cookie value ("" none) */
void brl_cookie_response(BrLoader *l, const char *url, const char *site, const char *set_cookie);

#endif
