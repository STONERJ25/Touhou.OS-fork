/*
 * libhttp's WebSocket client (RFC 6455): the opening handshake over ws: and wss: (TLS through libtls, the certificate checked as
 * http_get checks it), frames with the client's masking, fragmentation, ping and pong, the closing handshake with its codes and
 * reasons, UTF-8 checked in text messages and close reasons, limits on frames and messages, and timeouts. Written from RFC 6455
 * (the WebSocket Protocol), RFC 3629 (UTF-8), FIPS 180-4 (SHA-1, which the handshake's accept value needs) and RFC 4648 (base64).
 * No extension is offered (permessage-deflate, RFC 7692, is not done), so every frame with an RSV bit fails the connection.
 *
 * Three layers, as in http.h, so that a program with its own event loop (the browser) can take what it needs:
 *
 *   pure pieces   http_ws_new_key, http_ws_accept_of, http_ws_request_build, the answer's checks, frame headers, masking, the
 *                 close codes, an incremental UTF-8 check, and HttpWsParser, a push parser for frames: no I/O, no allocation
 *   a connection  HttpWs: http_ws_open resolves and connects (blocking, with timeouts); everything after that (the TLS handshake,
 *                 the request, the answer, frames both ways, the closing handshake) is done by http_ws_service without ever
 *                 waiting, so a thread can poll the connection's socket together with its own descriptors
 *   blocking use  http_ws_connect opens and waits for the handshake; http_ws_wait polls and services once:
 *
 *     HttpWsOptions o = { .on_message = got, .ctx = &state };
 *     HttpWsResult r;
 *     HttpWs *w = http_ws_connect("wss://example.org/chat", &o, &r);
 *     if (!w) { fprintf(stderr, "%s\n", r.error_text); return 1; }
 *     http_ws_send(w, HTTP_WS_TEXT, "hello", 5);
 *     while (http_ws_state(w) != HTTP_WS_CLOSED) http_ws_wait(w, 1000);     // got() is called for every message
 *     http_ws_free(w);
 *
 * One thread at a time may use a connection.
 */
#ifndef LIBHTTP_WS_H
#define LIBHTTP_WS_H

#include <stddef.h>
#include <stdint.h>
#include <http.h>
#include <tls.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"   /* RFC 6455 1.3: appended to the key before it is hashed */

/* opcodes (RFC 6455 5.2) */
enum { HTTP_WS_CONT = 0x0, HTTP_WS_TEXT = 0x1, HTTP_WS_BINARY = 0x2, HTTP_WS_CLOSE = 0x8, HTTP_WS_PING = 0x9, HTTP_WS_PONG = 0xA };

/* status codes of a Close frame (RFC 6455 7.4.1); 1005 and 1006 are never sent, they say "no code" and "no Close frame" */
enum {
    HTTP_WS_NORMAL = 1000, HTTP_WS_GOING_AWAY = 1001, HTTP_WS_PROTOCOL_ERROR = 1002, HTTP_WS_UNACCEPTABLE = 1003,
    HTTP_WS_NO_STATUS = 1005, HTTP_WS_ABNORMAL = 1006, HTTP_WS_INVALID_DATA = 1007, HTTP_WS_POLICY = 1008,
    HTTP_WS_TOO_BIG = 1009, HTTP_WS_EXTENSION = 1010, HTTP_WS_INTERNAL = 1011,
};

/* connection states (the WebSocket API's readyState has the same numbers) */
enum { HTTP_WS_CONNECTING = 0, HTTP_WS_OPEN = 1, HTTP_WS_CLOSING = 2, HTTP_WS_CLOSED = 3 };

#define HTTP_WS_MAX_CONTROL 125          /* a control frame's payload at most (RFC 6455 5.5) */
#define HTTP_WS_MAX_REASON 123           /* a close reason: 125 bytes less the code */
#define HTTP_WS_FRAGMENT (64u << 10)     /* a message longer than this is sent as several frames, so that a pong or a close can go between them */

/* ---- the opening handshake (RFC 6455 4.1) ---- */

int  http_ws_new_key(char key[25]);                       /* a fresh Sec-WebSocket-Key: 16 random bytes in base64; 0, or -1 without random numbers */
void http_ws_accept_of(const char *key, char out[29]);    /* base64(SHA-1(key GUID)): the Sec-WebSocket-Accept the server must answer key with */
/* The request: "GET path HTTP/1.1" with Host, Upgrade: websocket, Connection: Upgrade, Sec-WebSocket-Key, Sec-WebSocket-Version: 13,
 * Origin (when origin is not NULL), Sec-WebSocket-Protocol (when protocols is a non-empty list "a, b"), then extra ("Name: value\r\n"
 * lines, may be NULL). u is the http(s) URL of the ws(s) one. Returns the length, or < 0 when it does not fit. */
long http_ws_request_build(char *buf, size_t cap, const HttpUrl *u, const char *key, const char *origin, const char *protocols, const char *extra);
/* Whether protocols ("a, b", or "a,b") is a list of distinct tokens a client may offer (RFC 6455 4.1 item 10); "" and NULL are */
int  http_ws_protocols_ok(const char *protocols);

/* The client's checks of the server's answer (RFC 6455 4.1, "the client MUST validate the server's response", items 1 to 6): hand
 * every header field of the answer to http_ws_answer_field, then call http_ws_answer_check with its status. */
typedef struct HttpWsAnswer {
    int upgrade;                         /* Upgrade: websocket */
    int connection;                      /* Connection lists the token Upgrade */
    int accepts;                         /* Sec-WebSocket-Accept fields seen */
    char accept[64];
    int protocols;                       /* Sec-WebSocket-Protocol fields seen */
    char protocol[128];
    char extensions[200];                /* what Sec-WebSocket-Extensions named ("" none) */
} HttpWsAnswer;
void http_ws_answer_field(HttpWsAnswer *a, const char *name, const char *value);
/* 0 when the answer completes the handshake; else HTTP_E_WS_HANDSHAKE and why says what failed. key: the key that was sent; protocols:
 * what was offered (NULL or "" for nothing); require_protocol: when some were offered the server must choose one (the WHATWG
 * WebSocket standard's rule; RFC 6455 lets it choose none). */
int  http_ws_answer_check(const HttpWsAnswer *a, int status, const char *key, const char *protocols, int require_protocol, char *why, size_t cap);

/* ---- frames (RFC 6455 5) ---- */

/* A frame's header in out (2 to 14 bytes): FIN, the opcode, the payload length in its shortest form, and the masking key when mask is
 * not NULL (a client masks every frame). Returns its length. */
size_t http_ws_frame_header(uint8_t out[14], int fin, int opcode, uint64_t len, const uint8_t *mask);
/* XORs n bytes of a payload with the masking key, the first of them being byte `offset` of the payload (RFC 6455 5.3) */
void   http_ws_mask(uint8_t *data, size_t n, const uint8_t mask[4], uint64_t offset);
/* A code a Close frame may carry: 1000 to 1003, 1007 to 1014, 3000 to 4999 (RFC 6455 7.4, and the IANA registry's 1012 to 1014) */
int    http_ws_close_code_ok(int code);
/* UTF-8 (RFC 3629) checked in pieces: begin with state 0 and pass each call's result to the next; -1 when the bytes cannot be UTF-8
 * (an overlong form, a surrogate, a code point past U+10FFFF, a stray or missing continuation byte). The text is complete and valid
 * when the last piece leaves 0. */
int    http_ws_utf8(int state, const uint8_t *data, size_t n);

/* The frames a server sends, parsed as they arrive (fed in pieces of any size). Data frames are handed on in pieces with the opcode of
 * their message (TEXT or BINARY, also for continuation frames) and fin set on the last piece of the message; a control frame comes
 * whole. Every rule a client must enforce is checked, and the first one broken stops the parser with the code to fail the connection
 * with: 1002 (an RSV bit, an unknown opcode, a fragmented or long control frame, a masked frame from a server, a continuation without
 * a message or a new message inside one, a length not in its shortest form or with the top bit set, a Close frame of one byte or
 * with a code that may not be sent), 1007 (a text message or a close reason that is not UTF-8), 1009 (a message longer than
 * max_message). A parser made with from_client reads a client's frames (they must be masked) instead: for tests and servers. */
typedef struct HttpWsParser {
    int (*on_data)(void *ctx, int opcode, const uint8_t *data, size_t n, int fin);   /* non-zero stops (HTTP_E_CALLBACK) */
    int (*on_control)(void *ctx, int opcode, const uint8_t *data, size_t n);          /* PING, PONG, CLOSE (checked); non-zero stops */
    void *ctx;
    uint64_t max_message;                /* 0: no limit */
    int from_client;
    /* the parser's own state */
    int state;
    uint8_t head[14];
    int head_n, head_need;
    int fin, opcode, masked;
    uint8_t mask[4];
    uint64_t len, got;                   /* the frame's payload: its length, the bytes seen */
    int msg_opcode;                      /* the message in progress (TEXT, BINARY), 0 between messages */
    uint64_t msg_len;
    int utf8;                            /* the UTF-8 state of a text message */
    uint8_t ctl[HTTP_WS_MAX_CONTROL];
    int close_code;                      /* why it stopped: the code to fail the connection with */
    char err[160];
} HttpWsParser;
void http_ws_parser_init(HttpWsParser *p, int (*on_data)(void *, int, const uint8_t *, size_t, int),
                         int (*on_control)(void *, int, const uint8_t *, size_t), void *ctx, uint64_t max_message, int from_client);
int  http_ws_parser_feed(HttpWsParser *p, const uint8_t *data, size_t n);   /* 0, or HTTP_E_WS_PROTOCOL / HTTP_E_CALLBACK (p->err says why) */

/* ---- a connection ---- */

typedef struct HttpWs HttpWs;

typedef struct HttpWsResult {
    int status;                          /* the answer's status (101 when the handshake succeeded), 0 before one came */
    char protocol[128];                  /* the subprotocol the server chose, "" for none */
    char extensions[200];                /* the extensions in use: always "" (none is offered) */
    int tls;                             /* the connection is wss: and its certificate was checked */
    int tls_error;                       /* TLS_E_* when error is HTTP_E_TLS */
    /* how it ended (state CLOSED) */
    int close_code;                      /* the code of the server's Close frame, 1005 when it had none, 1006 when none came */
    char close_reason[HTTP_WS_MAX_REASON + 1];   /* its reason (UTF-8) */
    int clean;                           /* the closing handshake was completed before the connection ended (RFC 6455 7.1.4) */
    int failed;                          /* the connection was failed (RFC 6455 7.1.7): the handshake, a protocol error, the connection lost */
    int sent_code;                       /* the code of the Close frame this side sent (0: none was sent) */
    int error;                           /* 0 or HTTP_E_*: what failed it */
    char error_text[512];
} HttpWsResult;

typedef struct HttpWsOptions {
    const TlsConfig *tls;                /* for wss: NULL: the defaults (the default root store) */
    const char *origin;                  /* the Origin header (a browser's page), or NULL for none */
    const char *protocols;               /* subprotocols to offer, "a, b" (distinct tokens), or NULL */
    int require_protocol;                /* when protocols were offered, an answer that chose none fails the handshake (WHATWG) */
    const char *extra_headers;           /* more request header lines ("Name: value\r\n": cookies, User-Agent), checked as http_get does */
    int connect_timeout_ms;              /* the name lookup and the TCP connection: 0: 20 s */
    int handshake_timeout_ms;            /* from the connection to the end of the answer's header, TLS included, in total: 0: 30 s */
    int close_timeout_ms;                /* the closing handshake, from the first Close frame to the end of the connection: 0: 5 s */
    uint64_t max_message;                /* the largest message taken; a longer one fails the connection with 1009: 0: 16 MiB */
    size_t max_header_bytes;             /* the answer's header: 0: 64 KiB */
    void (*on_event)(void *ctx, const char *line);                      /* "connecting to HOST port N" (after the name lookup), TLS */
    int (*on_header)(void *ctx, const char *name, const char *value);   /* every field of the answer (Set-Cookie); non-zero fails it */
    void (*on_tls)(void *ctx, const TlsInfo *info);                     /* after the TLS handshake */
    /* The events of the connection, in the order they happen, from inside http_ws_service (or http_ws_close and http_ws_fail):
     * on_open when the handshake is done (before the first message); on_message for a whole message: text (valid UTF-8) or binary,
     * its bytes malloc'd with a NUL after them: return 1 to keep them (free() them yourself), 0 to leave them to the library, < 0 to
     * fail the connection (1011); on_closing when the server's Close frame came (its code, 1005 for none, and its reason); on_close
     * once, when the connection has ended (CLOSED: the result says how). Any may be NULL. */
    void (*on_open)(void *ctx, const HttpWsResult *r);
    int (*on_message)(void *ctx, int opcode, uint8_t *data, size_t n);
    void (*on_closing)(void *ctx, int code, const char *reason);
    void (*on_close)(void *ctx, const HttpWsResult *r);
    void *ctx;
} HttpWsOptions;

/* Resolves the host and connects (blocking, at most connect_timeout_ms), then starts the opening handshake, which http_ws_service
 * carries on. url: ws:// or wss:// (http:// and https:// are taken for them). NULL when the URL, the name or the connection failed
 * (r says why). The options are copied (their strings too), the callbacks are kept. */
HttpWs *http_ws_open(const char *url, const HttpWsOptions *o, HttpWsResult *r);
/* http_ws_open, then services the connection until the handshake is done: NULL (r says why, the connection freed) unless it is OPEN
 * (or CLOSING already: a server that sent its Close at once) */
HttpWs *http_ws_connect(const char *url, const HttpWsOptions *o, HttpWsResult *r);

int    http_ws_fd(const HttpWs *w);
short  http_ws_poll_events(const HttpWs *w);   /* POLLIN, POLLOUT or both: what to wait for (0 once CLOSED) */
int    http_ws_ready(const HttpWs *w);         /* bytes already decrypted wait: service it without waiting for the socket */
int    http_ws_timeout(const HttpWs *w);       /* milliseconds until a deadline of the connection (the handshake, the close), -1 none */
/* Does what can be done now: the handshake's next steps, writing what is queued (when writable), reading and parsing what arrived
 * (when readable; at most max_read bytes, 0: no limit: a caller that cannot take more messages yet gives a small number or does not
 * set readable), deadlines. Returns the state. Callbacks run inside it. */
int    http_ws_service(HttpWs *w, int readable, int writable, size_t max_read);
int    http_ws_wait(HttpWs *w, int timeout_ms);   /* polls for what the connection wants (at most timeout_ms), then services it; the state */
int    http_ws_state(const HttpWs *w);
const HttpWsResult *http_ws_result(const HttpWs *w);
/* Queues a message (TEXT: the caller's UTF-8, sent as it is; BINARY), split into frames of HTTP_WS_FRAGMENT bytes, each masked
 * with a fresh key. 0, or -1 when the connection is not OPEN (or memory is short). */
int    http_ws_send(HttpWs *w, int opcode, const void *data, size_t n);
int    http_ws_ping(HttpWs *w, const void *data, size_t n);      /* n <= 125 */
size_t http_ws_buffered(const HttpWs *w);   /* payload bytes queued by http_ws_send and not yet handed to the network */
uint64_t http_ws_written(const HttpWs *w);  /* payload bytes of http_ws_send's messages handed to the network so far (frames dropped
                                               because the connection closed never count) */
size_t http_ws_partial(const HttpWs *w);    /* bytes of the incoming message being put together */
/* Starts the closing handshake (RFC 6455 7.1.2) after what is queued: code 0 sends a Close frame without a body, else the code and
 * the reason (at most 123 bytes of UTF-8). While CONNECTING the connection is failed instead (1006). Nothing when CLOSING or CLOSED. */
void   http_ws_close(HttpWs *w, int code, const char *reason);
/* Fails the connection (RFC 6455 7.1.7): what is queued is dropped, a Close frame with code (when not 0) is tried once, the TCP
 * connection is closed at once; CLOSED, failed, close_code 1006. */
void   http_ws_fail(HttpWs *w, int code, const char *why);
void   http_ws_free(HttpWs *w);             /* closes the socket (no handshake) and frees */

#ifdef __cplusplus
}
#endif
#endif
