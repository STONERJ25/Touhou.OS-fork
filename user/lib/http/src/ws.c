/*
 * The WebSocket client of libhttp (httpws.h). Written from RFC 6455 (the WebSocket Protocol: 4.1 the client's opening handshake,
 * 5 the frames, 7 the closing, 7.4 the status codes), RFC 3629 (UTF-8), FIPS 180-4 (SHA-1) and RFC 4648 (base64).
 *
 * A connection is a small state machine driven by http_ws_service, which never waits: while CONNECTING it runs the TLS handshake
 * (libtls in its non-blocking mode), writes the request and reads the answer through the HTTP response parser (parse.c reads a 101
 * as a final answer without a body, and says how many bytes belonged to it: what follows is already the first frame); once OPEN it
 * reads frames through HttpWsParser and writes what is queued. Two queues go out: control frames (pong, the reply to a Close)
 * between the frames of a long message, and the data frames, the client's own Close frame last (RFC 6455 5.5.1: no data after it).
 *
 * Closing (RFC 6455 7): the side that starts it sends a Close frame, the other answers with one, the server closes TCP first and
 * the client waits for that at most close_timeout_ms. The connection is "clean" when both Close frames went before the end;
 * close_code is the code the server's Close frame carried (1005: it had none; 1006: none came). A connection that is failed
 * (7.1.7: a broken handshake or frame, the TCP connection lost while open) is closed at once, after one try at a Close frame
 * with the reason's code (1002, 1007, 1009) when it was open.
 */
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#else
#include <gensokyo.h>
#endif
#include <http.h>
#include <httpws.h>
#include <netconn.h>
#include "httpint.h"

/* ---------------------------------------------------------------------------------------------------- SHA-1, base64, random */

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void sha1_block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                     k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);   k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                     k = 0xCA62C1D6u; }
        uint32_t t = ROL(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ROL(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

/* FIPS 180-4 6.1 over the concatenation of two strings (the handshake hashes the key and the GUID) */
static void sha1_two(const char *x, const char *y, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    uint8_t blk[64];
    size_t n = 0;
    uint64_t total = 0;
    for (int part = 0; part < 2; part++)
        for (const char *s = part ? y : x; *s; s++) {
            blk[n++] = (uint8_t)*s;
            total++;
            if (n == 64) { sha1_block(h, blk); n = 0; }
        }
    blk[n++] = 0x80;                                                 /* 5.1.1: a one bit, zeros, the length in bits */
    if (n > 56) { memset(blk + n, 0, 64 - n); sha1_block(h, blk); n = 0; }
    memset(blk + n, 0, 56 - n);
    for (int i = 0; i < 8; i++) blk[56 + i] = (uint8_t)((total * 8) >> (56 - 8 * i));
    sha1_block(h, blk);
    for (int i = 0; i < 5; i++) { out[4 * i] = (uint8_t)(h[i] >> 24); out[4 * i + 1] = (uint8_t)(h[i] >> 16); out[4 * i + 2] = (uint8_t)(h[i] >> 8); out[4 * i + 3] = (uint8_t)h[i]; }
}

static void base64(const uint8_t *d, size_t n, char *out) {           /* RFC 4648 4, with padding; out holds 4 * ceil(n / 3) + 1 */
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out[o++] = A[v >> 18];
        out[o++] = A[(v >> 12) & 63];
        out[o++] = i + 1 < n ? A[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? A[v & 63] : '=';
    }
    out[o] = 0;
}

/* the kernel's random numbers (TouhouOS: its ChaCha20 generator; Linux, for the host tests: getrandom) */
static int os_random(void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        size_t k = n > 256 ? 256 : n;
#ifdef __linux__
        long r = (long)getrandom(p, k, 0);
#else
        long r = gap_getrandom(p, k);
#endif
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

int http_ws_new_key(char key[25]) {
    uint8_t nonce[16];
    if (os_random(nonce, sizeof nonce) != 0) { key[0] = 0; return -1; }
    base64(nonce, sizeof nonce, key);
    return 0;
}

void http_ws_accept_of(const char *key, char out[29]) {
    uint8_t d[20];
    sha1_two(key, HTTP_WS_GUID, d);
    base64(d, sizeof d, out);
}

/* ---------------------------------------------------------------------------------------------------- the handshake's pieces */

static int tchar(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c && strchr("!#$%&'*+-.^_`|~", c));
}

/* the next element of a comma-separated list: *p advances past it; false at the end. Spaces and tabs around it are not part of it. */
static int next_item(const char **p, const char **s, size_t *n) {
    const char *q = *p;
    for (;;) {
        while (*q == ' ' || *q == '\t') q++;
        if (*q != ',') break;
        q++;
    }
    if (!*q) return 0;
    const char *e = q;
    while (*e && *e != ',') e++;
    *p = e;
    while (e > q && (e[-1] == ' ' || e[-1] == '\t')) e--;
    *s = q;
    *n = (size_t)(e - q);
    return 1;
}

int http_ws_protocols_ok(const char *protocols) {
    if (!protocols) return 1;
    const char *p = protocols, *s, *t;
    size_t n, m;
    for (const char *c = protocols; *c; c++) if (!tchar((unsigned char)*c) && *c != ',' && *c != ' ' && *c != '\t') return 0;
    while (next_item(&p, &s, &n)) {
        for (size_t i = 0; i < n; i++) if (!tchar((unsigned char)s[i])) return 0;        /* (a space inside one: two tokens without a comma) */
        const char *q = p;
        while (next_item(&q, &t, &m)) if (m == n && !memcmp(s, t, n)) return 0;            /* RFC 6455 4.1 item 10: each one once */
    }
    return 1;
}

static int has_line(const char *extra, const char *name) {           /* name with its colon, lower case */
    size_t n = strlen(name);
    for (const char *p = extra; p && *p;) {
        if (strncasecmp(p, name, n) == 0) return 1;
        const char *nl = strchr(p, '\n');
        p = nl ? nl + 1 : NULL;
    }
    return 0;
}

long http_ws_request_build(char *buf, size_t cap, const HttpUrl *u, const char *key, const char *origin, const char *protocols, const char *extra) {
    char host[HTTP_MAX_HOST + 16];
    int v6 = strchr(u->host, ':') != NULL, def = strcmp(u->scheme, "https") == 0 ? 443 : 80;
    if (u->port != def) snprintf(host, sizeof host, "%s%s%s:%d", v6 ? "[" : "", u->host, v6 ? "]" : "", u->port);
    else snprintf(host, sizeof host, "%s%s%s", v6 ? "[" : "", u->host, v6 ? "]" : "");
    int prot = protocols && *protocols;
    const char *agent = extra && has_line(extra, "user-agent:") ? "" : "User-Agent: libhttp/1.0 (TouhouOS)\r\n";
    int n = snprintf(buf, cap, "GET %s HTTP/1.1\r\nHost: %s\r\n%sUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n%s%s%s%s%s%s%s\r\n", u->path, host, agent, key,
                     origin ? "Origin: " : "", origin ? origin : "", origin ? "\r\n" : "",
                     prot ? "Sec-WebSocket-Protocol: " : "", prot ? protocols : "", prot ? "\r\n" : "", extra ? extra : "");
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

static void trimmed(const char *v, char *out, size_t cap) {
    while (*v == ' ' || *v == '\t') v++;
    size_t n = strlen(v);
    while (n && (v[n - 1] == ' ' || v[n - 1] == '\t')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(out, v, n);
    out[n] = 0;
}

void http_ws_answer_field(HttpWsAnswer *a, const char *name, const char *value) {
    char v[200];
    trimmed(value, v, sizeof v);
    if (!strcasecmp(name, "Upgrade")) a->upgrade = a->upgrade >= 0 && !strcasecmp(v, "websocket") ? 1 : -1;   /* every Upgrade field says websocket */
    else if (!strcasecmp(name, "Connection")) {
        const char *p = value, *s;
        size_t n;
        while (next_item(&p, &s, &n)) if (n == 7 && !strncasecmp(s, "upgrade", 7)) a->connection = 1;
    } else if (!strcasecmp(name, "Sec-WebSocket-Accept")) {
        a->accepts++;
        snprintf(a->accept, sizeof a->accept, "%.63s", v);
    } else if (!strcasecmp(name, "Sec-WebSocket-Protocol") && v[0]) {  /* (an empty value chooses none) */
        a->protocols++;
        snprintf(a->protocol, sizeof a->protocol, "%.127s", v);
    } else if (!strcasecmp(name, "Sec-WebSocket-Extensions") && v[0]) {
        size_t l = strlen(a->extensions);
        snprintf(a->extensions + l, sizeof a->extensions - l, "%s%s", l ? ", " : "", v);
    }
}

int http_ws_answer_check(const HttpWsAnswer *a, int status, const char *key, const char *protocols, int require_protocol, char *why, size_t cap) {
    char expect[29];
    if (status != 101) { snprintf(why, cap, "the server answered with status %d instead of 101 Switching Protocols", status); return HTTP_E_WS_HANDSHAKE; }
    if (a->upgrade != 1) { snprintf(why, cap, "the answer has no \"Upgrade: websocket\""); return HTTP_E_WS_HANDSHAKE; }
    if (!a->connection) { snprintf(why, cap, "the answer's Connection field does not name Upgrade"); return HTTP_E_WS_HANDSHAKE; }
    http_ws_accept_of(key, expect);
    if (a->accepts != 1 || strcmp(a->accept, expect)) {
        if (!a->accepts) snprintf(why, cap, "the answer has no Sec-WebSocket-Accept");
        else snprintf(why, cap, "the answer's Sec-WebSocket-Accept is \"%.60s\", not %s, the value for the key that was sent", a->accepts > 1 ? "(several)" : a->accept, expect);
        return HTTP_E_WS_HANDSHAKE;
    }
    if (a->extensions[0]) { snprintf(why, cap, "the server uses the extension \"%.100s\", which was not offered", a->extensions); return HTTP_E_WS_HANDSHAKE; }
    int offered = protocols && *protocols;
    if (a->protocols) {
        const char *p = protocols ? protocols : "", *s;
        size_t n, pl = strlen(a->protocol);
        int found = 0;
        while (a->protocols == 1 && next_item(&p, &s, &n)) if (n == pl && !memcmp(s, a->protocol, n)) found = 1;
        if (!found) {
            snprintf(why, cap, "the server chose the subprotocol \"%.100s\"%s", a->protocol, offered ? ", which was not offered" : ", and none was offered");
            return HTTP_E_WS_HANDSHAKE;
        }
    } else if (offered && require_protocol) {
        snprintf(why, cap, "the server chose none of the subprotocols offered (%.100s)", protocols);
        return HTTP_E_WS_HANDSHAKE;
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------------------- frames */

size_t http_ws_frame_header(uint8_t out[14], int fin, int opcode, uint64_t len, const uint8_t *mask) {
    size_t n = 0;
    out[n++] = (uint8_t)((fin ? 0x80 : 0) | (opcode & 0x0F));
    uint8_t m = mask ? 0x80 : 0;
    if (len < 126) out[n++] = (uint8_t)(m | len);
    else if (len <= 0xFFFF) { out[n++] = m | 126; out[n++] = (uint8_t)(len >> 8); out[n++] = (uint8_t)len; }
    else {
        out[n++] = m | 127;
        for (int i = 7; i >= 0; i--) out[n++] = (uint8_t)(len >> (8 * i));
    }
    if (mask) { memcpy(out + n, mask, 4); n += 4; }
    return n;
}

void http_ws_mask(uint8_t *d, size_t n, const uint8_t mask[4], uint64_t off) {
    for (size_t i = 0; i < n; i++) d[i] ^= mask[(off + i) & 3];
}

int http_ws_close_code_ok(int code) {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

/* The state: the continuation bytes still needed (bits 0-1) and the range of the next one (bits 2-4: 0 the usual 80..BF; after E0
 * A0..BF, after ED 80..9F (no surrogates), after F0 90..BF, after F4 80..8F (nothing past U+10FFFF): RFC 3629 4) */
int http_ws_utf8(int st, const uint8_t *d, size_t n) {
    if (st < 0) return -1;
    int need = st & 3, sp = st >> 2;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = d[i];
        if (!need) {
            if (c < 0x80) continue;
            if (c >= 0xC2 && c <= 0xDF) { need = 1; sp = 0; }
            else if (c == 0xE0) { need = 2; sp = 1; }
            else if (c == 0xED) { need = 2; sp = 2; }
            else if (c >= 0xE1 && c <= 0xEF) { need = 2; sp = 0; }
            else if (c == 0xF0) { need = 3; sp = 3; }
            else if (c >= 0xF1 && c <= 0xF3) { need = 3; sp = 0; }
            else if (c == 0xF4) { need = 3; sp = 4; }
            else return -1;                                         /* 80..C1 (a stray continuation, an overlong two-byte form), F5..FF */
            continue;
        }
        uint8_t lo = 0x80, hi = 0xBF;
        if (sp == 1) lo = 0xA0;
        else if (sp == 2) hi = 0x9F;
        else if (sp == 3) lo = 0x90;
        else if (sp == 4) hi = 0x8F;
        if (c < lo || c > hi) return -1;
        sp = 0;
        need--;
    }
    return need | sp << 2;
}

enum { P_HEAD, P_DATA, P_ERROR };

static int pfail(HttpWsParser *p, int code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int pfail(HttpWsParser *p, int code, const char *fmt, ...) {
    if (p->state != P_ERROR) {
        p->close_code = code;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(p->err, sizeof p->err, fmt, ap);
        va_end(ap);
    }
    p->state = P_ERROR;
    return HTTP_E_WS_PROTOCOL;
}

void http_ws_parser_init(HttpWsParser *p, int (*on_data)(void *, int, const uint8_t *, size_t, int),
                         int (*on_control)(void *, int, const uint8_t *, size_t), void *ctx, uint64_t max_message, int from_client) {
    memset(p, 0, sizeof *p);
    p->on_data = on_data;
    p->on_control = on_control;
    p->ctx = ctx;
    p->max_message = max_message;
    p->from_client = from_client;
    p->state = P_HEAD;
    p->head_need = 2;
}

/* the first two bytes are in: what they say, and how many header bytes there are in all */
static int head_two(HttpWsParser *p) {
    uint8_t b0 = p->head[0], b1 = p->head[1];
    p->fin = b0 >> 7;
    p->opcode = b0 & 15;
    p->masked = b1 >> 7;
    int l7 = b1 & 127;
    if (b0 & 0x70) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a frame with an RSV bit set (no extension was agreed on)");
    if ((p->opcode >= 3 && p->opcode <= 7) || p->opcode >= 0xB) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a frame with the unknown opcode %d", p->opcode);
    if (p->masked != (p->from_client != 0)) return pfail(p, HTTP_WS_PROTOCOL_ERROR, p->from_client ? "a client's frame that is not masked" : "a masked frame from the server");
    if (p->opcode >= 8) {
        if (!p->fin) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a fragmented control frame");
        if (l7 > HTTP_WS_MAX_CONTROL) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a control frame longer than 125 bytes");
    } else if (p->opcode == HTTP_WS_CONT) {
        if (!p->msg_opcode) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a continuation frame without a message to continue");
    } else if (p->msg_opcode) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a new message before the fragmented one was finished");
    p->head_need = 2 + (l7 == 126 ? 2 : l7 == 127 ? 8 : 0) + (p->masked ? 4 : 0);
    return 0;
}

static int frame_end(HttpWsParser *p);

/* the whole header is in: the length and the mask */
static int head_all(HttpWsParser *p) {
    int l7 = p->head[1] & 127, k = 2;
    uint64_t len = (uint64_t)l7;
    if (l7 == 126) {
        len = (uint64_t)p->head[2] << 8 | p->head[3];
        k = 4;
        if (len < 126) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a frame length that is not in its shortest form (RFC 6455 5.2)");
    } else if (l7 == 127) {
        len = 0;
        for (int i = 0; i < 8; i++) len = len << 8 | p->head[2 + i];
        k = 10;
        if (len >> 63) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a frame length with its most significant bit set");
        if (len <= 0xFFFF) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a frame length that is not in its shortest form (RFC 6455 5.2)");
    }
    if (p->masked) memcpy(p->mask, p->head + k, 4);
    p->len = len;
    p->got = 0;
    if (p->opcode < 8) {
        uint64_t before = p->opcode == HTTP_WS_CONT ? p->msg_len : 0;
        if (p->max_message && (len > p->max_message || before + len > p->max_message))
            return pfail(p, HTTP_WS_TOO_BIG, "a message longer than the %llu bytes this side takes", (unsigned long long)p->max_message);
        if (p->opcode != HTTP_WS_CONT) { p->msg_opcode = p->opcode; p->msg_len = 0; p->utf8 = 0; }
        p->msg_len += len;
    }
    p->state = P_DATA;
    return len == 0 ? frame_end(p) : 0;
}

/* a piece of a data frame's payload, unmasked */
static int data_piece(HttpWsParser *p, const uint8_t *d, size_t n, int last) {
    int end = last && p->fin;
    if (p->msg_opcode == HTTP_WS_TEXT) {
        p->utf8 = http_ws_utf8(p->utf8, d, n);
        if (p->utf8 < 0 || (end && p->utf8 != 0)) return pfail(p, HTTP_WS_INVALID_DATA, "a text message that is not UTF-8");
    }
    if (p->on_data && p->on_data(p->ctx, p->msg_opcode, d, n, end)) { p->state = P_ERROR; snprintf(p->err, sizeof p->err, "the receiver stopped"); return HTTP_E_CALLBACK; }
    return 0;
}

static int frame_end(HttpWsParser *p) {
    p->state = P_HEAD;
    p->head_n = 0;
    p->head_need = 2;
    if (p->opcode < 8) {
        if (p->len == 0) {                                           /* an empty frame still says whether the message ends */
            int rc = data_piece(p, (const uint8_t *)"", 0, 1);
            if (rc) return rc;
        }
        if (p->fin) { p->msg_opcode = 0; p->msg_len = 0; }
        return 0;
    }
    size_t n = (size_t)p->len;
    if (p->opcode == HTTP_WS_CLOSE && n) {                           /* RFC 6455 5.5.1: a code (two bytes) and a reason in UTF-8, or nothing */
        if (n == 1) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a Close frame with one byte of body");
        int code = p->ctl[0] << 8 | p->ctl[1];
        if (!http_ws_close_code_ok(code)) return pfail(p, HTTP_WS_PROTOCOL_ERROR, "a Close frame with the code %d, which may not be sent", code);
        if (http_ws_utf8(0, p->ctl + 2, n - 2) != 0) return pfail(p, HTTP_WS_INVALID_DATA, "a Close frame whose reason is not UTF-8");
    }
    if (p->on_control && p->on_control(p->ctx, p->opcode, p->ctl, n)) { p->state = P_ERROR; snprintf(p->err, sizeof p->err, "the receiver stopped"); return HTTP_E_CALLBACK; }
    return 0;
}

int http_ws_parser_feed(HttpWsParser *p, const uint8_t *d, size_t n) {
    size_t i = 0;
    while (i < n) {
        if (p->state == P_ERROR) return p->close_code ? HTTP_E_WS_PROTOCOL : HTTP_E_CALLBACK;
        if (p->state == P_HEAD) {
            while (i < n && p->head_n < p->head_need) {
                p->head[p->head_n++] = d[i++];
                if (p->head_n == 2) {
                    int rc = head_two(p);
                    if (rc) return rc;
                }
            }
            if (p->head_n == p->head_need) {
                int rc = head_all(p);
                if (rc) return rc;
            }
            continue;
        }
        size_t take = n - i;                                         /* P_DATA */
        if ((uint64_t)take > p->len - p->got) take = (size_t)(p->len - p->got);
        int last = p->got + take == p->len;
        if (p->opcode >= 8) {
            memcpy(p->ctl + p->got, d + i, take);
            if (p->masked) http_ws_mask(p->ctl + p->got, take, p->mask, p->got);
        } else if (p->masked) {
            uint8_t buf[4096];                                       /* unmasked a slice at a time: the input is the caller's */
            for (size_t k = 0; k < take;) {
                size_t m = take - k < sizeof buf ? take - k : sizeof buf;
                memcpy(buf, d + i + k, m);
                http_ws_mask(buf, m, p->mask, p->got + k);
                int rc = data_piece(p, buf, m, last && k + m == take);
                if (rc) return rc;
                k += m;
            }
        } else {
            int rc = data_piece(p, d + i, take, last);
            if (rc) return rc;
        }
        p->got += take;
        i += take;
        if (last) {
            int rc = frame_end(p);
            if (rc) return rc;
        }
    }
    return p->state == P_ERROR ? (p->close_code ? HTTP_E_WS_PROTOCOL : HTTP_E_CALLBACK) : 0;
}

/* ---------------------------------------------------------------------------------------------------- the connection */

typedef struct Out {                                                 /* a frame ready for the wire (masked) */
    struct Out *next;
    size_t len, off;                                                 /* its bytes, those written */
    size_t payload;                                                  /* the payload bytes that count for http_ws_buffered */
    int close;                                                       /* it is a Close frame */
    int pong;
    uint8_t data[];
} Out;

enum { PH_TLS, PH_SEND, PH_ANSWER };

struct HttpWs {
    HttpWsOptions o;
    char *origin, *protocols, *extra;                                /* the options' strings, copied */
    HttpUrl url;
    int fd;
    TlsConn *tls;
    int state, phase;
    long long deadline;                                              /* of the handshake or of the closing; 0: none */
    char key[25];
    char *req;
    size_t req_len, req_off;
    HttpParser hp;
    HttpWsAnswer ans;
    HttpWsParser fp;
    HttpWsResult r;
    Out *ctl, *data;                                                 /* the two queues: control frames, data frames */
    size_t buffered;
    uint64_t written;
    uint8_t *msg;                                                    /* the message being put together */
    size_t msg_len, msg_cap;
    int close_queued, close_sent, close_received;
    int closed_reported;
    int unflushed;                                                   /* TLS holds bytes the socket did not take yet */
    uint8_t rnd[64];                                                 /* masking keys come from here, 16 frames per call for random numbers */
    int rnd_n;
};

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void event(HttpWs *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void event(HttpWs *w, const char *fmt, ...) {
    if (!w->o.on_event) return;
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    w->o.on_event(w->o.ctx, buf);
}

static void set_error(HttpWsResult *r, int err, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_error(HttpWsResult *r, int err, const char *fmt, ...) {
    if (r->error) return;                                            /* the first cause is the one that counts */
    r->error = err;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->error_text, sizeof r->error_text, fmt, ap);
    va_end(ap);
}

static void free_queue(Out **q) {
    for (Out *o = *q; o;) {
        Out *n = o->next;
        free(o);
        o = n;
    }
    *q = NULL;
}

/* the end of the connection: the socket closed, the result final, on_close called once */
static void finish(HttpWs *w) {
    if (w->state == HTTP_WS_CLOSED) return;
    w->state = HTTP_WS_CLOSED;
    w->deadline = 0;
    if (w->tls) { tls_close(w->tls); w->tls = NULL; }
    if (w->fd >= 0) { close(w->fd); w->fd = -1; }
    free_queue(&w->ctl);
    free_queue(&w->data);
    free(w->msg);
    w->msg = NULL;
    w->msg_len = w->msg_cap = 0;
    if (!w->close_received) w->r.close_code = HTTP_WS_ABNORMAL;
    w->r.clean = w->close_sent && w->close_received && !w->r.failed;
    if (!w->closed_reported) {
        w->closed_reported = 1;
        if (w->o.on_close) w->o.on_close(w->o.ctx, &w->r);
    }
}

/* > 0 bytes, 0 nothing now, -1 the end of the connection, else an HTTP_E_* error */
static long t_read(HttpWs *w, uint8_t *buf, size_t n) {
    if (w->tls) {
        long r = tls_read(w->tls, buf, n);
        if (r > 0) return r;
        if (r == 0 || r == TLS_E_TRUNCATED) return -1;              /* close_notify, or the end without it: the frames say where data ends */
        if (r == TLS_WANT_READ || r == TLS_WANT_WRITE) return 0;
        set_error(&w->r, HTTP_E_IO, "%s: %s", w->url.host, tls_error_string(w->tls));
        return HTTP_E_IO;
    }
    ssize_t r = recv(w->fd, buf, n, MSG_DONTWAIT);
    if (r > 0) return (long)r;
    if (r == 0) return -1;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    set_error(&w->r, HTTP_E_IO, "%s: the connection broke (%s)", w->url.host, strerror(errno));
    return HTTP_E_IO;
}

/* bytes taken (0: it would block), else an HTTP_E_* error */
static long t_write(HttpWs *w, const uint8_t *d, size_t n) {
    if (w->tls) {
        long r = tls_write(w->tls, d, n);
        if (r >= 0) return r;
        if (r == TLS_WANT_WRITE || r == TLS_WANT_READ) return 0;
        set_error(&w->r, HTTP_E_IO, "%s: %s", w->url.host, tls_error_string(w->tls));
        return HTTP_E_IO;
    }
    ssize_t r = send(w->fd, d, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (r >= 0) return (long)r;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    set_error(&w->r, HTTP_E_IO, "%s: sending failed (%s)", w->url.host, strerror(errno));
    return HTTP_E_IO;
}

static int t_flush(HttpWs *w) {                                      /* 0 everything is with the socket, 1 not yet, < 0 an error */
    w->unflushed = 0;
    if (!w->tls) return 0;
    int r = tls_flush(w->tls);
    if (r == 0) return 0;
    if (r == TLS_WANT_WRITE || r == TLS_WANT_READ) { w->unflushed = 1; return 1; }
    set_error(&w->r, HTTP_E_IO, "%s: %s", w->url.host, tls_error_string(w->tls));
    return HTTP_E_IO;
}

static int mask_key(HttpWs *w, uint8_t key[4]) {
    if (w->rnd_n < 4) {
        if (os_random(w->rnd, sizeof w->rnd) != 0) return -1;
        w->rnd_n = sizeof w->rnd;
    }
    memcpy(key, w->rnd + sizeof w->rnd - (size_t)w->rnd_n, 4);
    w->rnd_n -= 4;
    return 0;
}

static Out *make_frame(HttpWs *w, int fin, int opcode, const uint8_t *d, size_t n) {
    uint8_t key[4];
    if (mask_key(w, key) != 0) return NULL;
    Out *o = malloc(sizeof *o + 14 + n);
    if (!o) return NULL;
    memset(o, 0, sizeof *o);
    size_t h = http_ws_frame_header(o->data, fin, opcode, n, key);
    if (n) memcpy(o->data + h, d, n);
    http_ws_mask(o->data + h, n, key, 0);
    o->len = h + n;
    o->close = opcode == HTTP_WS_CLOSE;
    o->pong = opcode == HTTP_WS_PONG;
    return o;
}

static void append(Out **q, Out *o) {
    while (*q) q = &(*q)->next;
    *q = o;
}

/* writes what is queued: a data frame already begun first, then the control frames, then the data frames. 0 or an error. */
static int write_some(HttpWs *w) {
    for (;;) {
        Out **q = w->data && w->data->off ? &w->data : w->ctl ? &w->ctl : w->data ? &w->data : NULL;
        if (!q || w->close_sent) break;
        Out *o = *q;
        long k = t_write(w, o->data + o->off, o->len - o->off);
        if (k < 0) return (int)k;
        if (k == 0) break;
        o->off += (size_t)k;
        if (o->off < o->len) continue;
        *q = o->next;
        w->buffered -= o->payload;
        w->written += o->payload;
        if (o->close) {                                              /* nothing goes after a Close frame (RFC 6455 5.5.1) */
            w->close_sent = 1;
            free_queue(&w->ctl);
            free_queue(&w->data);
            w->buffered = 0;
        }
        free(o);
    }
    int f = t_flush(w);
    return f < 0 ? f : 0;
}

static void queue_close(HttpWs *w, int code, const char *reason, int as_control) {
    uint8_t body[2 + HTTP_WS_MAX_REASON] = { 0 };
    size_t n = 0;
    if (code) {
        body[0] = (uint8_t)(code >> 8);
        body[1] = (uint8_t)code;
        n = 2;
        size_t rl = reason ? strlen(reason) : 0;
        if (rl > HTTP_WS_MAX_REASON) rl = HTTP_WS_MAX_REASON;
        if (rl) memcpy(body + 2, reason, rl);
        n += rl;
    }
    Out *o = make_frame(w, 1, HTTP_WS_CLOSE, body, n);
    if (!o) return;
    w->close_queued = 1;
    w->r.sent_code = code ? code : HTTP_WS_NO_STATUS;
    append(as_control ? &w->ctl : &w->data, o);
    if (!w->deadline) w->deadline = mono_ms() + w->o.close_timeout_ms;
}

/* RFC 6455 7.1.7 */
static void fail_now(HttpWs *w, int code, int err, const char *why) {
    if (w->state == HTTP_WS_CLOSED) return;
    set_error(&w->r, err, "%s", why);
    w->r.failed = 1;
    if (w->state != HTTP_WS_CONNECTING && code && !w->close_sent && w->fd >= 0) {   /* one try at a Close frame, after the frame being written */
        Out *keep = w->data && w->data->off ? w->data : NULL;
        if (keep) { Out *rest = keep->next; keep->next = NULL; free_queue(&rest); w->data = keep; }
        else free_queue(&w->data);
        free_queue(&w->ctl);
        w->close_queued = 0;
        queue_close(w, code, NULL, 1);
        write_some(w);
    }
    finish(w);
}

void http_ws_fail(HttpWs *w, int code, const char *why) { if (w) fail_now(w, code, HTTP_E_CALLBACK, why ? why : "the connection was failed by its user"); }

/* the parser's callbacks */
static int fr_data(void *ctx, int opcode, const uint8_t *d, size_t n, int fin) {
    HttpWs *w = ctx;
    if (w->msg_len + n + 1 > w->msg_cap) {
        size_t cap = w->msg_cap ? w->msg_cap : 4096;
        while (cap < w->msg_len + n + 1) cap *= 2;
        uint8_t *m = realloc(w->msg, cap);
        if (!m) { set_error(&w->r, HTTP_E_NOMEM, "out of memory for a message of %zu bytes", w->msg_len + n); return 1; }
        w->msg = m;
        w->msg_cap = cap;
    }
    if (n) memcpy(w->msg + w->msg_len, d, n);
    w->msg_len += n;
    if (!fin) return 0;
    uint8_t *m = w->msg;
    size_t len = w->msg_len;
    m[len] = 0;
    w->msg = NULL;
    w->msg_len = w->msg_cap = 0;
    int keep = w->o.on_message ? w->o.on_message(w->o.ctx, opcode, m, len) : 0;
    if (keep != 1) free(m);
    if (keep < 0) { set_error(&w->r, HTTP_E_CALLBACK, "the receiver of the messages stopped the connection"); return 1; }
    return 0;
}

static int fr_control(void *ctx, int opcode, const uint8_t *d, size_t n) {
    HttpWs *w = ctx;
    if (opcode == HTTP_WS_PING && !w->close_queued) {                /* RFC 6455 5.5.2: a Pong with the same data; one waiting is replaced (5.5.3) */
        for (Out **q = &w->ctl; *q; q = &(*q)->next)
            if ((*q)->pong && !(*q)->off) { Out *old = *q; *q = old->next; free(old); break; }
        Out *o = make_frame(w, 1, HTTP_WS_PONG, d, n);
        if (o) append(&w->ctl, o);
    } else if (opcode == HTTP_WS_CLOSE && !w->close_received) {
        w->close_received = 1;
        w->r.close_code = n >= 2 ? (d[0] << 8 | d[1]) : HTTP_WS_NO_STATUS;
        size_t rl = n > 2 ? n - 2 : 0;
        memcpy(w->r.close_reason, d + 2, rl);
        w->r.close_reason[rl] = 0;
        if (w->state == HTTP_WS_OPEN) w->state = HTTP_WS_CLOSING;
        if (!w->deadline) w->deadline = mono_ms() + w->o.close_timeout_ms;
        if (w->o.on_closing) w->o.on_closing(w->o.ctx, w->r.close_code, w->r.close_reason);
        if (!w->close_queued) {                                      /* the answer, after the frame being written; what was not begun is dropped */
            Out *keep = w->data && w->data->off ? w->data : NULL;
            if (keep) { Out *rest = keep->next; keep->next = NULL; free_queue(&rest); w->data = keep; }
            else free_queue(&w->data);
            w->buffered = keep ? keep->payload : 0;
            int code = w->r.close_code == HTTP_WS_NO_STATUS ? 0 : w->r.close_code;    /* echo the code (5.5.1); none for none */
            queue_close(w, code, NULL, 1);
        }
    }
    return 0;
}

static void opened(HttpWs *w) {
    w->state = HTTP_WS_OPEN;
    w->deadline = 0;
    w->r.status = 101;
    snprintf(w->r.protocol, sizeof w->r.protocol, "%s", w->ans.protocols ? w->ans.protocol : "");
    w->r.extensions[0] = 0;
    free(w->req);
    w->req = NULL;
    http_parser_free(&w->hp);
    event(w, "WebSocket open: %s%s%s", w->url.host, w->r.protocol[0] ? ", subprotocol " : "", w->r.protocol);
    if (w->o.on_open) w->o.on_open(w->o.ctx, &w->r);
}

/* frames that arrived: fed to the parser; a broken one fails the connection with its code */
static void feed_frames(HttpWs *w, const uint8_t *d, size_t n) {
    if (w->state == HTTP_WS_CLOSED || !n) return;
    int rc = http_ws_parser_feed(&w->fp, d, n);
    if (rc == HTTP_E_WS_PROTOCOL) {
        char why[400];
        snprintf(why, sizeof why, "%.200s: %.160s", w->url.host, w->fp.err);
        fail_now(w, w->fp.close_code, HTTP_E_WS_PROTOCOL, why);
    } else if (rc) {
        fail_now(w, HTTP_WS_INTERNAL, w->r.error ? w->r.error : HTTP_E_CALLBACK, w->r.error ? w->r.error_text : "the receiver of the messages stopped the connection");
    }
}

static int hp_status(void *ctx, int status, const char *reason) { HttpWs *w = ctx; (void)reason; w->r.status = status; return 0; }
static int hp_header(void *ctx, const char *name, const char *value) {
    HttpWs *w = ctx;
    http_ws_answer_field(&w->ans, name, value);
    return w->o.on_header ? w->o.on_header(w->o.ctx, name, value) : 0;
}
static int hp_done(void *ctx, int status) { (void)ctx; return status == 101 ? 0 : -1; }   /* anything but 101 ends the handshake: its body is not read */

/* the opening handshake's next steps, as far as they go without waiting */
static void handshake(HttpWs *w) {
    if (w->phase == PH_TLS) {
        int rc = tls_handshake(w->tls);
        if (rc == TLS_WANT_READ || rc == TLS_WANT_WRITE) return;
        if (w->o.on_tls) w->o.on_tls(w->o.ctx, tls_info(w->tls));
        if (rc < 0) {
            w->r.tls_error = rc;
            char why[400];
            snprintf(why, sizeof why, "%.120s: %.270s", w->url.host, tls_error_string(w->tls));
            fail_now(w, 0, HTTP_E_TLS, why);
            return;
        }
        const TlsInfo *ti = tls_info(w->tls);
        event(w, "%s, %s, %s; certificate %s", ti->version_name, ti->suite_name, ti->group_name, ti->insecure ? "NOT VERIFIED (--insecure)" : "verified");
        w->r.tls = 1;
        w->phase = PH_SEND;
    }
    if (w->phase == PH_SEND) {
        while (w->req_off < w->req_len) {
            long k = t_write(w, (const uint8_t *)w->req + w->req_off, w->req_len - w->req_off);
            if (k < 0) { fail_now(w, 0, HTTP_E_IO, w->r.error_text); return; }
            if (k == 0) return;
            w->req_off += (size_t)k;
        }
        int f = t_flush(w);
        if (f < 0) { fail_now(w, 0, HTTP_E_IO, w->r.error_text); return; }
        if (f) return;
        event(w, "GET %s (WebSocket handshake)", w->url.path);
        w->phase = PH_ANSWER;
    }
    uint8_t buf[16384];
    while (w->state == HTTP_WS_CONNECTING) {                         /* PH_ANSWER */
        long k = t_read(w, buf, sizeof buf);
        if (k == 0) return;
        if (k == -1) {
            char why[300];
            snprintf(why, sizeof why, "%.200s closed the connection %s", w->url.host, w->hp.header_bytes ? "in the middle of its answer to the WebSocket handshake" : "without answering the WebSocket handshake");
            fail_now(w, 0, HTTP_E_TRUNCATED, why);
            return;
        }
        if (k < 0) { fail_now(w, 0, HTTP_E_IO, w->r.error_text); return; }
        size_t used = 0;
        int rc = http_parser_feed(&w->hp, buf, (size_t)k, &used);
        if (rc == 0) continue;
        char why[400];
        if (rc < 0) {
            if (rc == HTTP_E_CALLBACK && w->r.status && w->r.status != 101) snprintf(why, sizeof why, "%.200s: the server answered with status %d instead of 101 Switching Protocols", w->url.host, w->r.status);
            else if (rc == HTTP_E_CALLBACK) snprintf(why, sizeof why, "%.200s: the answer to the WebSocket handshake was refused by its reader", w->url.host);
            else snprintf(why, sizeof why, "%.200s: %.160s", w->url.host, w->hp.err);
            fail_now(w, 0, rc == HTTP_E_CALLBACK ? HTTP_E_WS_HANDSHAKE : rc, why);
            return;
        }
        char reason[300];
        if (http_ws_answer_check(&w->ans, w->hp.status, w->key, w->protocols, w->o.require_protocol, reason, sizeof reason)) {
            snprintf(why, sizeof why, "%.80s: %.300s", w->url.host, reason);
            fail_now(w, 0, HTTP_E_WS_HANDSHAKE, why);
            return;
        }
        opened(w);
        feed_frames(w, buf + used, (size_t)k - used);                /* what came after the answer: already frames */
    }
}

/* the closing handshake's deadline passed */
static void close_late(HttpWs *w) {
    if (w->close_sent && w->close_received) { finish(w); return; }  /* both Close frames went: only the server's TCP close is missing */
    set_error(&w->r, HTTP_E_TIMEOUT, "%s: the closing handshake did not finish within %d ms", w->url.host, w->o.close_timeout_ms);
    finish(w);
}

int http_ws_service(HttpWs *w, int readable, int writable, size_t max_read) {
    (void)writable;                                                  /* (a write is tried whenever something waits: it never blocks) */
    if (!w || w->state == HTTP_WS_CLOSED) return HTTP_WS_CLOSED;
    if (w->state == HTTP_WS_CONNECTING) {
        handshake(w);
        if (w->state == HTTP_WS_CONNECTING) {
            if (w->deadline && mono_ms() >= w->deadline) {
                char why[300];
                snprintf(why, sizeof why, "%.200s did not complete the WebSocket handshake within %d s", w->url.host, w->o.handshake_timeout_ms / 1000);
                fail_now(w, 0, HTTP_E_TIMEOUT, why);
            }
            return w->state;
        }
        readable = 1;                                                /* (the leftovers are in; more may be waiting) */
    }
    if (w->state != HTTP_WS_CLOSED && (readable || http_ws_ready(w))) {
        uint8_t buf[16384];
        size_t total = 0;
        while (w->state != HTTP_WS_CLOSED && (!max_read || total < max_read)) {
            size_t want = sizeof buf;
            if (max_read && max_read - total < want) want = max_read - total;
            long k = t_read(w, buf, want);
            if (k == 0) break;
            if (k == -1) {                                           /* the end of the connection */
                if (w->close_received) {
                    write_some(w);                                   /* (our answer, if it can still go: clean when it did) */
                    finish(w);
                } else if (w->state == HTTP_WS_OPEN) {
                    char why[300];
                    snprintf(why, sizeof why, "%.200s closed the connection without a closing handshake", w->url.host);
                    fail_now(w, 0, HTTP_E_TRUNCATED, why);        /* RFC 6455 7.2.1: lost while open: failed */
                } else finish(w);                                    /* while closing: not clean, not failed */
                break;
            }
            if (k < 0) { fail_now(w, 0, HTTP_E_IO, w->r.error_text); break; }
            total += (size_t)k;
            feed_frames(w, buf, (size_t)k);
            if (w->state != HTTP_WS_CLOSED && w->ctl && write_some(w) < 0) { fail_now(w, 0, HTTP_E_IO, w->r.error_text); break; }   /* a pong or our Close at once */
        }
    }
    if (w->state != HTTP_WS_CLOSED && write_some(w) < 0) fail_now(w, 0, HTTP_E_IO, w->r.error_text);   /* (with nothing queued: a TLS flush) */
    /* after both Close frames the server closes first (RFC 6455 7.1.1); the deadline covers one that does not */
    if (w->state != HTTP_WS_CLOSED && w->deadline && mono_ms() >= w->deadline) close_late(w);
    return w->state;
}

int http_ws_fd(const HttpWs *w) { return w ? w->fd : -1; }
int http_ws_state(const HttpWs *w) { return w ? w->state : HTTP_WS_CLOSED; }
const HttpWsResult *http_ws_result(const HttpWs *w) { return w ? &w->r : NULL; }
size_t http_ws_buffered(const HttpWs *w) { return w ? w->buffered : 0; }
uint64_t http_ws_written(const HttpWs *w) { return w ? w->written : 0; }
size_t http_ws_partial(const HttpWs *w) { return w ? w->msg_len : 0; }
int http_ws_ready(const HttpWs *w) { return w && w->tls && w->state != HTTP_WS_CLOSED && tls_pending(w->tls) > 0; }

short http_ws_poll_events(const HttpWs *w) {
    if (!w || w->state == HTTP_WS_CLOSED) return 0;
    if (w->state == HTTP_WS_CONNECTING) {
        if (w->phase == PH_TLS) return tls_poll_events(w->tls);   /* (the handshake keeps its "want" exact) */
        if (w->phase == PH_SEND) return POLLOUT;
        return (short)(POLLIN | (w->unflushed ? POLLOUT : 0));
    }
    short ev = POLLIN;                                               /* (not tls_poll_events: it keeps asking for POLLOUT after a flush that waited) */
    if (((w->ctl || w->data) && !w->close_sent) || w->unflushed) ev |= POLLOUT;
    return ev;
}

int http_ws_timeout(const HttpWs *w) {
    if (!w || w->state == HTTP_WS_CLOSED || !w->deadline) return -1;
    long long left = w->deadline - mono_ms();
    return left <= 0 ? 0 : left > 0x7fffffff ? 0x7fffffff : (int)left;
}

int http_ws_wait(HttpWs *w, int timeout_ms) {
    if (!w || w->state == HTTP_WS_CLOSED) return HTTP_WS_CLOSED;
    if (http_ws_ready(w)) return http_ws_service(w, 1, 1, 0);
    int t = http_ws_timeout(w);
    if (t >= 0 && (timeout_ms < 0 || t < timeout_ms)) timeout_ms = t;
    struct pollfd p = { w->fd, http_ws_poll_events(w), 0 };
    int n = poll(&p, 1, timeout_ms);
    if (n < 0 && errno != EINTR) { fail_now(w, 0, HTTP_E_IO, "waiting for the socket failed"); return w->state; }
    return http_ws_service(w, n > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR)), n > 0 && (p.revents & POLLOUT), 0);
}

int http_ws_send(HttpWs *w, int opcode, const void *data, size_t n) {
    if (!w || w->state != HTTP_WS_OPEN || w->close_queued || (opcode != HTTP_WS_TEXT && opcode != HTTP_WS_BINARY)) return -1;
    const uint8_t *d = data ? data : (const uint8_t *)"";
    Out *first = NULL, **tail = &first;
    size_t off = 0;
    do {                                                             /* frames of HTTP_WS_FRAGMENT bytes: the first with the opcode, the rest continuations */
        size_t k = n - off > HTTP_WS_FRAGMENT ? HTTP_WS_FRAGMENT : n - off;
        Out *o = make_frame(w, off + k == n, off ? HTTP_WS_CONT : opcode, d + off, k);
        if (!o) { free_queue(&first); return -1; }
        o->payload = k;
        *tail = o;
        tail = &o->next;
        off += k;
    } while (off < n);
    append(&w->data, first);
    w->buffered += n;
    return 0;
}

int http_ws_ping(HttpWs *w, const void *data, size_t n) {
    if (!w || w->state != HTTP_WS_OPEN || w->close_queued || n > HTTP_WS_MAX_CONTROL) return -1;
    Out *o = make_frame(w, 1, HTTP_WS_PING, data ? data : (const void *)"", n);
    if (!o) return -1;
    append(&w->ctl, o);
    return 0;
}

void http_ws_close(HttpWs *w, int code, const char *reason) {
    if (!w || w->state == HTTP_WS_CLOSED || w->state == HTTP_WS_CLOSING || w->close_queued) return;
    if (w->state == HTTP_WS_CONNECTING) {
        fail_now(w, 0, HTTP_E_CALLBACK, "the connection was closed before the handshake was done");
        return;
    }
    w->state = HTTP_WS_CLOSING;
    queue_close(w, code, reason, 0);                                  /* after the data queued before it */
}

void http_ws_free(HttpWs *w) {
    if (!w) return;
    w->closed_reported = 1;                                          /* (freed: nobody is told any more) */
    finish(w);
    http_parser_free(&w->hp);
    free(w->req);
    free(w->origin);
    free(w->protocols);
    free(w->extra);
    free(w);
}

static char *dup_opt(const char *s, int *bad) {
    if (!s) return NULL;
    char *d = strdup(s);
    if (!d) *bad = 1;
    return d;
}

HttpWs *http_ws_open(const char *url, const HttpWsOptions *o, HttpWsResult *r) {
    static const HttpWsOptions none;
    if (!o) o = &none;
    memset(r, 0, sizeof *r);
    r->close_code = HTTP_WS_ABNORMAL;
    r->failed = 1;
    char hurl[HTTP_MAX_PATH + 300];
    const char *rest = NULL, *scheme = NULL;
    if (url && !strncasecmp(url, "ws://", 5)) { scheme = "http"; rest = url + 2; }
    else if (url && !strncasecmp(url, "wss://", 6)) { scheme = "https"; rest = url + 3; }
    else if (url && (!strncasecmp(url, "http://", 7) || !strncasecmp(url, "https://", 8))) { scheme = ""; rest = url; }
    HttpUrl u;
    if (!rest || snprintf(hurl, sizeof hurl, "%s%s", scheme, rest) >= (int)sizeof hurl || http_url_parse(hurl, &u) != 0) {
        set_error(r, HTTP_E_URL, "'%.300s' is not a ws:// or wss:// URL this client can use", url ? url : "(null)");
        return NULL;
    }
    if (strchr(url, '#')) { set_error(r, HTTP_E_URL, "a WebSocket URL has no fragment ('%.300s')", url); return NULL; }
    if (!http_ws_protocols_ok(o->protocols)) { set_error(r, HTTP_E_REQUEST, "the subprotocols \"%.200s\" are not distinct tokens", o->protocols); return NULL; }
    if (o->extra_headers && !http_fields_ok(o->extra_headers)) {
        set_error(r, HTTP_E_REQUEST, "the request's header fields are malformed (a name that is not a token, or a CR, LF or NUL in a value): it is not sent");
        return NULL;
    }
    HttpWs *w = calloc(1, sizeof *w);
    if (!w) { set_error(r, HTTP_E_NOMEM, "out of memory"); return NULL; }
    w->fd = -1;
    w->o = *o;
    if (w->o.connect_timeout_ms <= 0) w->o.connect_timeout_ms = 20000;
    if (w->o.handshake_timeout_ms <= 0) w->o.handshake_timeout_ms = 30000;
    if (w->o.close_timeout_ms <= 0) w->o.close_timeout_ms = 5000;
    if (!w->o.max_message) w->o.max_message = 16u << 20;
    int bad = 0;
    w->origin = dup_opt(o->origin, &bad);
    w->protocols = dup_opt(o->protocols, &bad);
    w->extra = dup_opt(o->extra_headers, &bad);
    w->o.origin = w->origin;
    w->o.protocols = w->protocols;
    w->o.extra_headers = w->extra;
    w->o.tls = NULL;                                                 /* (used below only) */
    w->url = u;
    w->r.close_code = HTTP_WS_ABNORMAL;
    if (bad) { set_error(r, HTTP_E_NOMEM, "out of memory"); http_ws_free(w); return NULL; }
    if (http_ws_new_key(w->key) != 0) { set_error(r, HTTP_E_NOMEM, "no random numbers for the handshake's key"); http_ws_free(w); return NULL; }
    size_t cap = strlen(u.path) + (w->extra ? strlen(w->extra) : 0) + (w->origin ? strlen(w->origin) : 0) + (w->protocols ? strlen(w->protocols) : 0) + HTTP_MAX_HOST + 400;
    w->req = malloc(cap);
    long rl = w->req ? http_ws_request_build(w->req, cap, &u, w->key, w->origin, w->protocols, w->extra) : -1;
    if (rl < 0) { set_error(r, HTTP_E_NOMEM, "out of memory"); http_ws_free(w); return NULL; }
    w->req_len = (size_t)rl;
    HttpCallbacks cb = { hp_status, hp_header, hp_done, NULL, w };
    http_parser_init(&w->hp, &cb, 0);
    w->hp.max_header_bytes = o->max_header_bytes;
    http_ws_parser_init(&w->fp, fr_data, fr_control, w, w->o.max_message, 0);

    /* the name (the browser serialises lookups until "connecting to"), then the connection (netconn.c, RFC 8305) */
    char service[8];
    snprintf(service, sizeof service, "%d", u.port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;
    int gai = getaddrinfo(u.host, service, &hints, &res);
    if (gai == EAI_NONAME || gai == EAI_FAIL || (gai == 0 && !res)) {   /* a machine without an address still reaches its own names */
        if (res) freeaddrinfo(res);
        res = NULL;
        hints.ai_flags = 0;
        if (getaddrinfo(u.host, service, &hints, &res) == 0) gai = 0;
    }
    event(w, "connecting to %s port %d", u.host, u.port);
    if (gai != 0 || !res) {
        set_error(r, HTTP_E_DNS, "%s: the name does not resolve (%s)", u.host, gai_strerror(gai ? gai : EAI_NONAME));
        if (res) freeaddrinfo(res);
        http_ws_free(w);
        return NULL;
    }
    int err = 0;
    int ms = w->o.connect_timeout_ms;
    w->fd = netconn_connect(res, ms < NETCONN_ATTEMPT_MS ? ms : NETCONN_ATTEMPT_MS, NETCONN_STAGGER_MS, ms, &err, NULL);
    freeaddrinfo(res);
    if (w->fd < 0) {
        if (err == ETIMEDOUT || err == EAGAIN) set_error(r, HTTP_E_TIMEOUT, "%s port %d: no answer to the connection attempt", u.host, u.port);
        else set_error(r, HTTP_E_CONNECT, "%s port %d: %s", u.host, u.port, strerror(err));
        http_ws_free(w);
        return NULL;
    }
    event(w, "connected to %s port %d", u.host, u.port);
    int one = 1;
    setsockopt(w->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    w->deadline = mono_ms() + w->o.handshake_timeout_ms;             /* TLS, the request and the answer's header together */
    w->phase = PH_SEND;
    if (!strcmp(u.scheme, "https")) {
        TlsConfig cfg;
        if (o->tls) cfg = *o->tls;
        else memset(&cfg, 0, sizeof cfg);
        if (!cfg.alpn) cfg.alpn = "http/1.1";                        /* the handshake is an HTTP/1.1 request (RFC 6455 4.1) */
        cfg.flags |= TLS_NONBLOCK;
        if (!cfg.handshake_timeout_ms || cfg.handshake_timeout_ms > w->o.handshake_timeout_ms) cfg.handshake_timeout_ms = w->o.handshake_timeout_ms;
        w->tls = tls_new(w->fd, u.host, &cfg);
        if (!w->tls) { set_error(r, HTTP_E_NOMEM, "out of memory for TLS"); http_ws_free(w); return NULL; }
        w->phase = PH_TLS;
        tls_handshake(w->tls);                                       /* the ClientHello goes now: until then nothing would wake a poll */
    }
    w->r.failed = 0;
    w->r.close_code = HTTP_WS_ABNORMAL;
    *r = w->r;
    return w;
}

HttpWs *http_ws_connect(const char *url, const HttpWsOptions *o, HttpWsResult *r) {
    HttpWs *w = http_ws_open(url, o, r);
    if (!w) return NULL;
    while (http_ws_state(w) == HTTP_WS_CONNECTING) http_ws_wait(w, 1000);
    *r = w->r;
    if (http_ws_state(w) != HTTP_WS_OPEN && http_ws_state(w) != HTTP_WS_CLOSING) {
        http_ws_free(w);
        return NULL;
    }
    return w;
}
