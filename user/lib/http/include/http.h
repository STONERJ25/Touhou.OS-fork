/*
 * libhttp: a small HTTP/1.1 client for TouhouOS. RFC 9110 (semantics), RFC 9112 (message syntax), RFC 3986 (URLs), RFC 6265
 * (cookies). TLS comes from libtls (<tls.h>), gzip and deflate from libz (<z.h>).
 *
 * Three layers, so that a program with its own event loop (the browser) can take the lower ones:
 *
 *   URLs        http_url_parse, http_url_resolve, http_url_format
 *   messages    http_request_build writes a request; HttpParser is a push parser for responses: feed it the bytes as they
 *               arrive, split anywhere, and it calls back with the status line, each header, the body (de-chunked, and
 *               inflated with HTTP_DECODE) and the end. It never reads a socket itself.
 *   fetching    http_get: name lookup, TCP, TLS with certificate verification, the request, redirects, cookies, the body to a
 *               callback. Blocking, with timeouts.
 *
 *     HttpOptions o = { .on_body = write_out, .ctx = &file };
 *     HttpResult r;
 *     if (http_get("https://example.org/", &o, &r) == 0) printf("%d, %llu bytes\n", r.status, r.body_bytes);
 *     else fprintf(stderr, "%s\n", r.error_text);
 */
#ifndef LIBHTTP_H
#define LIBHTTP_H

#include <stddef.h>
#include <stdint.h>
#include <tls.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    HTTP_E_URL = -100,          /* not an http(s) URL this library can use */
    HTTP_E_DNS = -101,          /* the host name did not resolve */
    HTTP_E_CONNECT = -102,      /* no TCP connection */
    HTTP_E_TLS = -103,          /* the TLS handshake failed or the certificate was refused (HttpResult.tls_error says why) */
    HTTP_E_IO = -104,           /* the connection broke */
    HTTP_E_TIMEOUT = -105,
    HTTP_E_PARSE = -106,        /* a malformed response */
    HTTP_E_TOO_BIG = -107,      /* header lines or counts beyond the limits */
    HTTP_E_TRUNCATED = -108,    /* the connection ended before the body was complete (or, over TLS, without close_notify
                                   for a body that only the end of the connection delimits) */
    HTTP_E_DECODE = -109,       /* the gzip/deflate body is corrupt */
    HTTP_E_REDIRECTS = -110,    /* too many redirects */
    HTTP_E_CALLBACK = -111,     /* a callback asked to stop */
    HTTP_E_UNSUPPORTED = -112,  /* a transfer coding other than chunked */
    HTTP_E_NOMEM = -113,
    HTTP_E_REQUEST = -114,      /* the request cannot be sent as asked: header fields too long or malformed, a method that is
                                   not a token (it is refused whole, never cut) */
    HTTP_E_WS_HANDSHAKE = -115, /* WebSocket (httpws.h): the server's answer is not the handshake RFC 6455 4.1 asks for */
    HTTP_E_WS_PROTOCOL = -116,  /* WebSocket: the server broke the protocol (a bad frame, text that is not UTF-8, a message too big) */
};

/* ---- URLs ---- */
#define HTTP_MAX_HOST 256
#define HTTP_MAX_PATH 4096

typedef struct HttpUrl {
    char scheme[8];             /* "http" or "https" */
    char host[HTTP_MAX_HOST];   /* lower case; a dotted IPv4 address stays as it is */
    int port;                   /* the explicit port or the scheme's default */
    int explicit_port;
    char path[HTTP_MAX_PATH];   /* path and query, "/" at least, no fragment; percent-encoded as needed on the wire */
} HttpUrl;

int  http_url_parse(const char *s, HttpUrl *u);                                  /* 0 or HTTP_E_URL */
int  http_url_resolve(const HttpUrl *base, const char *ref, HttpUrl *out);       /* RFC 3986 5.2: a Location header against the URL */
int  http_url_format(const HttpUrl *u, char *buf, size_t cap);                   /* "https://host[:port]/path"; the length or < 0 */

/* ---- requests ---- */
/* "GET /path HTTP/1.1" with Host, User-Agent, Accept, Accept-Encoding (gzip, deflate when decode), Connection: close, then
 * extra ("Name: value\r\n" lines, may be NULL). Returns the length, or < 0 if it does not fit. When extra has a User-Agent line
 * of its own, that one is sent instead of the library's. */
long http_request_build(char *buf, size_t cap, const char *method, const HttpUrl *u, const char *extra, int decode);

/* ---- responses: the push parser ---- */
#define HTTP_DECODE  0x01       /* inflate Content-Encoding gzip / x-gzip / deflate */
#define HTTP_HEAD    0x02       /* the response to a HEAD request: it has no body whatever its headers say */

typedef struct HttpCallbacks {
    int (*on_status)(void *ctx, int status, const char *reason);         /* every non-zero return stops the parser */
    int (*on_header)(void *ctx, const char *name, const char *value);    /* also for trailers after a chunked body */
    int (*on_headers_done)(void *ctx, int status);                        /* return 1 to discard the body (redirects), < 0 stop */
    int (*on_body)(void *ctx, const uint8_t *data, size_t n);
    void *ctx;
} HttpCallbacks;

enum { HTTP_FRAME_NONE, HTTP_FRAME_LENGTH, HTTP_FRAME_CHUNKED, HTTP_FRAME_CLOSE };

typedef struct HttpParser {
    HttpCallbacks cb;
    int flags;
    int state, error;
    int status, version_minor;
    int64_t content_length;     /* -1 when absent */
    int64_t remaining;          /* body bytes left in this message or chunk */
    int framing;                /* HTTP_FRAME_* */
    int chunked, te_other, discard;
    int encoding;               /* 0 none, 1 gzip, 2 deflate, 3 unknown (passed through) */
    void *z;                    /* the inflater, when decoding */
    int z_started, z_done, z_garbage;
    uint8_t zhead[2], zmagic[2];   /* the first bytes of a deflate body; of what follows a gzip member */
    int zhead_n, zmagic_n;
    char line[8192];
    size_t line_len;
    char held[8192];            /* the last field line (as long as a line may be: real servers send 4.5 KiB Content-Security-Policy fields), held back until the next line shows it is not folded */
    size_t header_bytes;
    size_t max_header_bytes;    /* 0: 64 KiB; set it after http_parser_init */
    int header_count;
    uint64_t body_wire, body_out;   /* bytes as received / as delivered */
    char err[160];
} HttpParser;

void http_parser_init(HttpParser *p, const HttpCallbacks *cb, int flags);
/* Feeds n bytes; *used (may be NULL) says how many belonged to the response. 0 more wanted, 1 the response is complete,
 * < 0 an HTTP_E_* error (p->err has a sentence). Interim 1xx responses are skipped. */
int  http_parser_feed(HttpParser *p, const uint8_t *data, size_t n, size_t *used);
/* The connection ended: 1 if that completes the response (a body delimited by the close), else HTTP_E_TRUNCATED */
int  http_parser_eof(HttpParser *p);
void http_parser_free(HttpParser *p);

/* ---- cookies (an optional jar, kept in memory) ---- */
typedef struct HttpCookieJar HttpCookieJar;
HttpCookieJar *http_jar_new(void);
void http_jar_free(HttpCookieJar *j);
void http_jar_set(HttpCookieJar *j, const HttpUrl *from, const char *set_cookie, int64_t now);   /* one Set-Cookie value */
int  http_jar_header(HttpCookieJar *j, const HttpUrl *to, int64_t now, char *buf, size_t cap);  /* "a=1; b=2" for a Cookie header */
int  http_jar_count(const HttpCookieJar *j);
/* How a browser uses the jar (RFC 6265bis): who asks, and whether the request is same-site. NULL: the HTTP API, same-site (what
 * http_jar_set and http_jar_header do). */
typedef struct HttpCookieContext {
    int script;                 /* the "non-HTTP" API (a page's document.cookie): HttpOnly cookies are neither seen nor set */
    int cross_site;             /* the request is cross-site: SameSite=Strict cookies stay home, Lax and unmarked ones too ... */
    int top_level_get;          /* ... unless this is a top-level navigation with a safe method */
} HttpCookieContext;
void http_jar_set_ctx(HttpCookieJar *j, const HttpUrl *from, const char *set_cookie, int64_t now, const HttpCookieContext *c);
int  http_jar_header_ctx(HttpCookieJar *j, const HttpUrl *to, int64_t now, const HttpCookieContext *c, char *buf, size_t cap);
/* A cookie as the jar keeps it, for a caller that saves the jar and reads it back (the browser's cookie file). */
enum { HTTP_SAMESITE_DEFAULT = 0, HTTP_SAMESITE_NONE, HTTP_SAMESITE_LAX, HTTP_SAMESITE_STRICT };
typedef struct HttpCookie {
    char name[256];
    char value[4096];
    char domain[HTTP_MAX_HOST];
    char path[1024];
    int host_only, secure, http_only, same_site;
    int64_t expires;            /* seconds since 1970; 0: a session cookie (it ends with the program) */
    uint64_t order;             /* creation order (kept for the Cookie header's order) */
} HttpCookie;
int  http_jar_get(const HttpCookieJar *j, int i, HttpCookie *out);   /* the i-th cookie, i < http_jar_count; 0 past the end */
/* Puts back a cookie that was kept (the order of the calls is the creation order); an expired or malformed one is dropped. */
void http_jar_put(HttpCookieJar *j, const HttpCookie *c, int64_t now);
uint64_t http_jar_changes(const HttpCookieJar *j);   /* counts every change: a caller that saves the jar saves when it moved */
/* Whether a domain (lowercase; one trailing dot is ignored) is a public suffix: a single label ("com"), or one of a short built-in
 * list of the common suffixes under which anyone may register ("co.uk", "com.au", "github.io"...; not the whole Public Suffix
 * List). No cookie may name one as its Domain (RFC 6265 5.3 step 5), and a site is one label more (the browser's SameSite). */
int http_public_suffix(const char *domain);

/* ---- fetching ---- */
typedef struct HttpResult HttpResult;

typedef struct HttpOptions {
    const TlsConfig *tls;       /* for https: NULL means the defaults (verification against the default root store) */
    int max_redirects;          /* 0: 10; < 0: do not follow */
    int timeout_ms;             /* connect, and the longest silence while reading; 0: 30 s */
    int no_decode;              /* do not ask for or inflate gzip/deflate */
    int head;                   /* HEAD instead of GET */
    const char *extra_headers;  /* "Name: value\r\n" lines */
    HttpCookieJar *jar;         /* NULL: no cookies */
    int (*on_body)(void *ctx, const uint8_t *data, size_t n);           /* the final response's body (non-zero stops) */
    void (*on_status)(void *ctx, int status, const char *reason);       /* every response's status line, redirects included */
    int (*on_header)(void *ctx, const char *name, const char *value);   /* every response's headers, redirects included */
    void (*on_event)(void *ctx, const char *line);                      /* progress for -v: connecting, TLS, redirects */
    void (*on_tls)(void *ctx, const TlsInfo *info);                      /* each TLS connection, after its handshake */
    void *ctx;
    /* The whole-request limits (a server that trickles its header one byte at a time resets the silence timeout with every byte: these
     * do not reset). 0 takes the default. */
    int connect_timeout_ms;     /* name lookup and TCP connection: 0: 20 s, or timeout_ms when that is shorter */
    int header_timeout_ms;      /* from the connection to the end of the response header, the TLS handshake and the request included,
                                   in total: 0: 30 s. The body is then limited by timeout_ms of silence and by the caller. */
    size_t max_header_bytes;    /* status line and header fields together: 0: 64 KiB (HTTP_E_TOO_BIG beyond it) */
    int handshake_timeout_ms;   /* the TLS handshake alone, in total (TlsConfig.handshake_timeout_ms): 0: what is left of header_timeout_ms
                                   when it starts (the handshake is part of the header's deadline); a shorter value of tls->handshake_timeout_ms
                                   wins. A late handshake is HTTP_E_TLS with tls_error TLS_E_TIMEOUT. */
    /* Methods other than GET (the browser's fetch and forms): the method, and a body sent with a Content-Length. A redirect follows
     * the Fetch standard's HTTP-redirect fetch: 301 and 302 turn a POST into a GET, 303 turns any method but HEAD into a GET (both
     * without the body), 307 and 308 repeat the method and the body. NULL method: GET (HEAD with `head`). */
    const char *method;
    const void *body;
    size_t body_len;
    /* Called before each request, the first and every redirect's, with the URL it goes to: the caller may append header lines
     * ("Name: value\r\n") to extra, which holds cap bytes and already has extra_headers (and the jar's Cookie line). The browser
     * adds its own cookies and the Origin header there, and learns which URL the Set-Cookie fields that follow came from. A nonzero
     * return stops the fetch before the request is sent (HTTP_E_CALLBACK): what a line that must go does not fit, or a redirect
     * the caller will not follow (the browser's CORS preflight across origins). Every field line, the caller's and the callback's,
     * is checked (a token name, no CR, LF or NUL in the value); a request whose fields do not fit or are malformed is refused
     * whole (HTTP_E_REQUEST), never cut: a cut header block would end in the body. */
    int (*on_request)(void *ctx, const HttpUrl *url, const char *method, char *extra, size_t cap);
} HttpOptions;

struct HttpResult {
    int status;                 /* of the final response (0 if none came) */
    char reason[64];
    char url[HTTP_MAX_PATH + 300];   /* the final URL, after redirects */
    int redirects;
    int downgraded;             /* a redirect led from https to http */
    int64_t content_length;     /* -1 when not given */
    uint64_t body_bytes;        /* delivered to on_body (decoded) */
    uint64_t wire_bytes;        /* body bytes as they came */
    char content_type[128];
    char content_encoding[32];
    int tls;                    /* the final response came over TLS */
    int tls_error;              /* TLS_E_* when error == HTTP_E_TLS */
    int error;                  /* 0 or HTTP_E_* */
    char error_text[512];
};

int http_get(const char *url, const HttpOptions *o, HttpResult *res);    /* 0 when a final response arrived (any status) */
const char *http_strerror(int err);

#ifdef __cplusplus
}
#endif
#endif
