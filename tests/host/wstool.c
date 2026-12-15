/*
 * wstool: libhttp's WebSocket client (user/lib/http/src/ws.c, httpws.h) from the command line, for tests/host/test_websocket.py.
 * Built with gcc, AddressSanitizer and UBSan against the same sources the OS builds.
 *
 *   wstool accept KEY                         the Sec-WebSocket-Accept for KEY
 *   wstool key                                a fresh Sec-WebSocket-Key
 *   wstool frame FIN OPCODE PAYLOADHEX [MASKHEX]   a frame's bytes (hex); wstool header FIN OPCODE LENGTH [MASKHEX]: its header alone
 *   wstool parse [client] [chunk=N] [max=N] HEX   the parser fed HEX (in pieces of N bytes): one line per event
 *   wstool utf8 HEX...                        the validator's state after each piece (-1: not UTF-8)
 *   wstool fuzz SEED ROUNDS                   random and broken frame streams through the parser, its promises checked
 *   wstool request URL KEY ORIGIN PROTOCOLS   the request (ORIGIN and PROTOCOLS "-" for none)
 *   wstool check STATUS KEY PROTOCOLS REQUIRE "Name: value"...   the client's checks of an answer: "ok" or "fail: why"
 *   wstool protocols LIST                     whether LIST may be offered (1 or 0)
 *   wstool client URL [option...] [step...]   a connection: options --protocols=P --require --origin=O --ca=FILE --max=N
 *                                             --hs-timeout=MS --close-timeout=MS --header=LINE; steps send:TEXT bin:HEX big:N
 *                                             ping:TEXT close:CODE[:REASON] fail:CODE wait:MS expect:N (messages so far, at most 10 s)
 *                                             end (until CLOSED, at most 20 s); one line per event
 */
#include <http.h>
#include <httpws.h>
#include <tls.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int unhex(const char *s, uint8_t *out, size_t cap) {
    size_t n = strlen(s), k = 0;
    if (n % 2) return -1;
    for (size_t i = 0; i < n && k < cap; i += 2) {
        unsigned v;
        if (sscanf(s + i, "%2x", &v) != 1) return -1;
        out[k++] = (uint8_t)v;
    }
    return (int)k;
}

static void hexout(const uint8_t *d, size_t n) {
    if (!n) { printf("-"); return; }
    for (size_t i = 0; i < n; i++) printf("%02x", d[i]);
}

/* ---------------------------------------------------------------- parse */

static int p_data(void *ctx, int op, const uint8_t *d, size_t n, int fin) {
    (void)ctx;
    printf("data %d %d ", op, fin);
    hexout(d, n);
    printf("\n");
    return 0;
}

static int p_control(void *ctx, int op, const uint8_t *d, size_t n) {
    (void)ctx;
    printf("control %d ", op);
    hexout(d, n);
    printf("\n");
    return 0;
}

static int cmd_parse(int argc, char **argv) {
    int client = 0;
    size_t chunk = 0;
    uint64_t max = 0;
    const char *hex = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "client")) client = 1;
        else if (!strncmp(argv[i], "chunk=", 6)) chunk = (size_t)atol(argv[i] + 6);
        else if (!strncmp(argv[i], "max=", 4)) max = (uint64_t)atoll(argv[i] + 4);
        else hex = argv[i];
    }
    if (!hex) return 2;
    size_t cap = strlen(hex) / 2 + 1;
    uint8_t *d = malloc(cap);
    int n = unhex(hex, d, cap);
    if (n < 0) { printf("bad hex\n"); free(d); return 2; }
    HttpWsParser p;
    http_ws_parser_init(&p, p_data, p_control, NULL, max, client);
    int rc = 0;
    for (size_t i = 0; i < (size_t)n && !rc;) {
        size_t k = chunk && chunk < (size_t)n - i ? chunk : (size_t)n - i;
        rc = http_ws_parser_feed(&p, d + i, k);
        i += k;
    }
    if (rc) printf("error %d %s\n", p.close_code, p.err);
    else printf("end\n");
    free(d);
    return 0;
}

/* ---------------------------------------------------------------- fuzz: random and broken frame streams through the parser
 *
 * wstool fuzz SEED ROUNDS: each round builds a stream of frames (every opcode, FIN or not, every length form, masked or not, text that
 * is UTF-8 or nearly), breaks it at random (bits flipped, bytes cut), and feeds it in random pieces to a parser with a random limit.
 * What the parser hands on is checked against what it promises (only TEXT and BINARY data, whole control frames of at most 125 bytes,
 * Close codes that may be sent, UTF-8 in text messages and close reasons, no more bytes than came in, messages within the limit);
 * AddressSanitizer and UBSan watch the rest. Prints one line: how many rounds ended in a refusal and how many parsed. */

static uint64_t g_rng;
static uint32_t rnd32(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 11); }

typedef struct { size_t in, data, msg; uint64_t max; int text; int utf8; uint8_t *tbuf; size_t tlen; int bad; } Fz;

static int fz_data(void *ctx, int op, const uint8_t *d, size_t n, int fin) {
    Fz *z = ctx;
    if (op != HTTP_WS_TEXT && op != HTTP_WS_BINARY) { printf("BAD data opcode %d\n", op); z->bad = 1; }
    z->data += n;
    z->msg += n;
    if (z->max && z->msg > z->max) { printf("BAD a message of %zu bytes passed the limit %llu\n", z->msg, (unsigned long long)z->max); z->bad = 1; }
    if (op == HTTP_WS_TEXT) z->utf8 = http_ws_utf8(z->utf8, d, n);
    if (fin) {
        if (op == HTTP_WS_TEXT && z->utf8 != 0) { printf("BAD a text message that is not UTF-8 was handed on\n"); z->bad = 1; }
        z->msg = 0;
        z->utf8 = 0;
    }
    if (z->data > z->in) { printf("BAD more data out (%zu) than in (%zu)\n", z->data, z->in); z->bad = 1; }
    return 0;
}

static int fz_control(void *ctx, int op, const uint8_t *d, size_t n) {
    Fz *z = ctx;
    if (op != HTTP_WS_CLOSE && op != HTTP_WS_PING && op != HTTP_WS_PONG) { printf("BAD control opcode %d\n", op); z->bad = 1; }
    if (n > HTTP_WS_MAX_CONTROL) { printf("BAD a control frame of %zu bytes\n", n); z->bad = 1; }
    if (op == HTTP_WS_CLOSE && n == 1) { printf("BAD a Close frame of one byte\n"); z->bad = 1; }
    if (op == HTTP_WS_CLOSE && n >= 2 && (!http_ws_close_code_ok(d[0] << 8 | d[1]) || http_ws_utf8(0, d + 2, n - 2) != 0)) { printf("BAD a Close frame with a bad code or reason\n"); z->bad = 1; }
    return 0;
}

/* one frame of a stream that is mostly well formed: a message's frames in order, control frames between them, text in whole UTF-8
 * characters; now and then something a client must refuse (an unknown opcode, a mask, a non-minimal length, a stray byte in text) */
static size_t fz_frame(uint8_t *out, size_t cap, int *in_msg, int *msg_op) {
    static const char *const chars[] = { "a", "Z", " ", "~", "\xC3\xA9", "\xE5\xB9\xBB", "\xF0\x9F\x8C\xB8", "\xEF\xBF\xBD" };
    int op, fin = 1, masked = rnd32() % 30 == 0, odd = rnd32() % 25 == 0;
    if (rnd32() % 4 == 0) op = (int[]){ HTTP_WS_PING, HTTP_WS_PONG, HTTP_WS_CLOSE }[rnd32() % 3];
    else if (*in_msg) op = odd ? (int)(1 + rnd32() % 2) : HTTP_WS_CONT;
    else op = odd ? (int)(rnd32() % 2 ? 0 : 3 + rnd32() % 4) : (int)(1 + rnd32() % 2);
    if (op < 8) fin = rnd32() % 2;
    else if (odd) fin = 0;
    size_t len = op >= 8 ? rnd32() % (odd ? 140 : 126) : rnd32() % 4 == 0 ? rnd32() % 3000 : rnd32() % 200;
    if (len > cap - 20) len = cap - 20;
    uint8_t mask[4] = { (uint8_t)rnd32(), (uint8_t)rnd32(), (uint8_t)rnd32(), (uint8_t)rnd32() };
    int text = op == HTTP_WS_TEXT || (op == HTTP_WS_CONT && *msg_op == HTTP_WS_TEXT) || op == HTTP_WS_CLOSE;
    uint8_t body[3100];
    size_t n = 0;
    if (op == HTTP_WS_CLOSE && len >= 2) {
        static const int codes[] = { 1000, 1001, 1002, 1003, 1007, 1011, 3000, 4999, 1005, 1006, 999, 5000 };
        int c = codes[rnd32() % (odd ? 12 : 8)];
        body[n++] = (uint8_t)(c >> 8);
        body[n++] = (uint8_t)c;
    }
    while (n < len) {
        if (text) {
            const char *ch = chars[rnd32() % 8];
            size_t k = strlen(ch);
            if (n + k > len) { body[n++] = 'x'; continue; }
            memcpy(body + n, ch, k);
            n += k;
        } else body[n++] = (uint8_t)rnd32();
    }
    if (odd && text && len) body[rnd32() % len] = (uint8_t)(0x80 + rnd32() % 0x80);
    uint8_t head[14];
    size_t h = http_ws_frame_header(head, fin, op, len, masked ? mask : NULL);
    if (rnd32() % 40 == 0 && len < 126) {                            /* a non-minimal length now and then */
        head[1] = (uint8_t)((head[1] & 0x80) | 126);
        memmove(head + 4, head + 2, h - 2);
        head[2] = 0;
        head[3] = (uint8_t)len;
        h += 2;
    }
    memcpy(out, head, h);
    memcpy(out + h, body, len);
    if (masked) http_ws_mask(out + h, len, mask, 0);
    if (op == HTTP_WS_TEXT || op == HTTP_WS_BINARY) { *msg_op = op; *in_msg = !fin; }
    else if (op == HTTP_WS_CONT && fin) *in_msg = 0;
    return h + len;
}

static int cmd_fuzz(int argc, char **argv) {
    if (argc < 4) return 2;
    g_rng = strtoull(argv[2], NULL, 10) * 2654435761u + 88172645463325252ull;
    int rounds = atoi(argv[3]);
    size_t cap = 1 << 17;
    uint8_t *buf = malloc(cap);
    long refused = 0, parsed = 0;
    for (int r = 0; r < rounds; r++) {
        size_t n = 0;
        int frames = 1 + rnd32() % 8, in_msg = 0, msg_op = 0;
        for (int f = 0; f < frames && n + 3200 < cap; f++) n += fz_frame(buf + n, cap - n, &in_msg, &msg_op);
        int flips = rnd32() % 3 == 0 ? 1 + rnd32() % 2 : 0;
        for (int k = 0; k < flips && n; k++) buf[rnd32() % n] ^= (uint8_t)(1u << (rnd32() % 8));
        if (n && rnd32() % 6 == 0) n = rnd32() % n;                  /* cut short */
        Fz z;
        memset(&z, 0, sizeof z);
        z.in = n;
        z.max = rnd32() % 4 == 0 ? 1 + rnd32() % 6000 : 0;
        HttpWsParser p;
        http_ws_parser_init(&p, fz_data, fz_control, &z, z.max, rnd32() % 30 == 0);
        int rc = 0;
        for (size_t i = 0; i < n && !rc;) {
            size_t k = 1 + rnd32() % 300;
            if (k > n - i) k = n - i;
            rc = http_ws_parser_feed(&p, buf + i, k);
            i += k;
        }
        if (rc && (p.close_code != 1002 && p.close_code != 1007 && p.close_code != 1009)) { printf("BAD a refusal with the code %d\n", p.close_code); z.bad = 1; }
        if (rc && !p.err[0]) { printf("BAD a refusal without a reason\n"); z.bad = 1; }
        if (z.bad) { printf("round %d of seed %s\n", r, argv[2]); free(buf); return 1; }
        if (rc) refused++; else parsed++;
    }
    printf("fuzz rounds=%d refused=%ld parsed=%ld\n", rounds, refused, parsed);
    free(buf);
    return 0;
}

/* ---------------------------------------------------------------- client */

typedef struct { int messages; } Client;

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void c_open(void *ctx, const HttpWsResult *r) { (void)ctx; printf("open protocol=%s status=%d tls=%d\n", r->protocol[0] ? r->protocol : "-", r->status, r->tls); fflush(stdout); }

static int c_message(void *ctx, int op, uint8_t *d, size_t n) {
    Client *c = ctx;
    c->messages++;
    if (op == HTTP_WS_TEXT && n <= 4000) printf("message text %zu %s\n", n, (char *)d);
    else {
        unsigned sum = 0;
        for (size_t i = 0; i < n; i++) sum = sum * 31 + d[i];
        printf("message %s %zu sum=%08x", op == HTTP_WS_TEXT ? "text" : "binary", n, sum);
        if (n <= 64) { printf(" "); hexout(d, n); }
        printf("\n");
    }
    fflush(stdout);
    return 0;
}

static void c_closing(void *ctx, int code, const char *reason) { (void)ctx; printf("closing %d %s\n", code, reason[0] ? reason : "-"); fflush(stdout); }

static void c_close(void *ctx, const HttpWsResult *r) {
    (void)ctx;
    printf("close code=%d clean=%d failed=%d sent=%d reason=%s error=%s\n", r->close_code, r->clean, r->failed, r->sent_code,
           r->close_reason[0] ? r->close_reason : "-", r->error_text[0] ? r->error_text : "-");
    fflush(stdout);
}

static void c_event(void *ctx, const char *line) { (void)ctx; printf("event %s\n", line); }

static void pump(HttpWs *w, double seconds) {
    double end = now_s() + seconds;
    while (http_ws_state(w) != HTTP_WS_CLOSED && now_s() < end) {
        int left = (int)((end - now_s()) * 1000) + 1;
        http_ws_wait(w, left < 100 ? left : 100);
    }
}

static int cmd_client(int argc, char **argv) {
    if (argc < 3) return 2;
    HttpWsOptions o;
    memset(&o, 0, sizeof o);
    Client cl = { 0 };
    o.on_open = c_open;
    o.on_message = c_message;
    o.on_closing = c_closing;
    o.on_close = c_close;
    o.on_event = getenv("WSTOOL_EVENTS") ? c_event : NULL;
    o.ctx = &cl;
    TlsConfig tc;
    memset(&tc, 0, sizeof tc);
    TlsTrust *trust = NULL;
    char headers[4096] = "";
    int first_step = 3;
    for (int i = 3; i < argc && !strncmp(argv[i], "--", 2); i++, first_step++) {
        const char *a = argv[i];
        if (!strncmp(a, "--protocols=", 12)) o.protocols = a + 12;
        else if (!strcmp(a, "--require")) o.require_protocol = 1;
        else if (!strncmp(a, "--origin=", 9)) o.origin = a + 9;
        else if (!strncmp(a, "--max=", 6)) o.max_message = (uint64_t)atoll(a + 6);
        else if (!strncmp(a, "--hs-timeout=", 13)) o.handshake_timeout_ms = atoi(a + 13);
        else if (!strncmp(a, "--close-timeout=", 16)) o.close_timeout_ms = atoi(a + 16);
        else if (!strncmp(a, "--header=", 9)) { strncat(headers, a + 9, sizeof headers - strlen(headers) - 3); strcat(headers, "\r\n"); }
        else if (!strncmp(a, "--ca=", 5)) {
            trust = tls_trust_new();
            if (!trust || tls_trust_load_file(trust, a + 5) <= 0) { printf("error: no roots in %s\n", a + 5); return 1; }
            tc.trust = trust;
            o.tls = &tc;
        }
    }
    if (headers[0]) o.extra_headers = headers;
    HttpWsResult r;
    HttpWs *w = http_ws_open(argv[2], &o, &r);
    if (!w) { printf("refused %d %s\n", r.error, r.error_text); tls_trust_free(trust); return 0; }
    double t0 = now_s();
    while (http_ws_state(w) == HTTP_WS_CONNECTING && now_s() - t0 < 60) http_ws_wait(w, 100);
    for (int i = first_step; i < argc && http_ws_state(w) != HTTP_WS_CLOSED; i++) {
        char *a = argv[i], *v = strchr(a, ':');
        if (v) v++;
        if (!strncmp(a, "send:", 5)) printf("send %d\n", http_ws_send(w, HTTP_WS_TEXT, v, strlen(v)));
        else if (!strncmp(a, "bin:", 4)) {
            uint8_t b[4096];
            int n = unhex(v, b, sizeof b);
            printf("send %d\n", n < 0 ? -9 : http_ws_send(w, HTTP_WS_BINARY, b, (size_t)n));
        } else if (!strncmp(a, "big:", 4)) {
            size_t n = (size_t)atoll(v);
            uint8_t *b = malloc(n ? n : 1);
            for (size_t k = 0; k < n; k++) b[k] = (uint8_t)(k * 7 + (k >> 8));
            unsigned sum = 0;
            for (size_t k = 0; k < n; k++) sum = sum * 31 + b[k];
            int rc = http_ws_send(w, HTTP_WS_BINARY, b, n);
            printf("send %d %zu sum=%08x buffered=%zu\n", rc, n, sum, http_ws_buffered(w));
            free(b);
        } else if (!strncmp(a, "ping:", 5)) printf("ping %d\n", http_ws_ping(w, v, strlen(v)));
        else if (!strncmp(a, "close:", 6)) {
            int code = atoi(v);
            char *reason = strchr(v, ':');
            http_ws_close(w, code, reason ? reason + 1 : NULL);
            printf("closing-sent %d\n", code);
        } else if (!strncmp(a, "fail:", 5)) http_ws_fail(w, atoi(v), "the tool failed it");
        else if (!strncmp(a, "wait:", 5)) pump(w, atof(v) / 1000.0);
        else if (!strncmp(a, "expect:", 7)) {
            int want = atoi(v);
            double end = now_s() + 10;
            while (cl.messages < want && http_ws_state(w) != HTTP_WS_CLOSED && now_s() < end) http_ws_wait(w, 100);
        } else if (!strcmp(a, "end")) pump(w, 20);
        else if (!strcmp(a, "buffered")) printf("buffered %zu\n", http_ws_buffered(w));
        fflush(stdout);
    }
    if (http_ws_state(w) != HTTP_WS_CLOSED) printf("state %d\n", http_ws_state(w));
    http_ws_free(w);
    tls_trust_free(trust);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *c = argv[1];
    if (!strcmp(c, "accept") && argc == 3) {
        char out[29];
        http_ws_accept_of(argv[2], out);
        printf("%s\n", out);
    } else if (!strcmp(c, "key")) {
        char k[25];
        if (http_ws_new_key(k) != 0) return 1;
        printf("%s\n", k);
    } else if (!strcmp(c, "frame") && argc >= 5) {
        uint8_t pay[4096], mask[4], out[14 + 4096];
        int n = !strcmp(argv[4], "-") ? 0 : unhex(argv[4], pay, sizeof pay);
        if (n < 0) return 2;
        int masked = argc > 5 && unhex(argv[5], mask, 4) == 4;
        size_t h = http_ws_frame_header(out, atoi(argv[2]), (int)strtol(argv[3], NULL, 0), (uint64_t)n, masked ? mask : NULL);
        memcpy(out + h, pay, (size_t)n);
        if (masked) http_ws_mask(out + h, (size_t)n, mask, 0);
        hexout(out, h + (size_t)n);
        printf("\n");
    } else if (!strcmp(c, "header") && argc >= 5) {                 /* header FIN OPCODE LENGTH [MASKHEX]: the header alone */
        uint8_t mask[4], out[14];
        int masked = argc > 5 && unhex(argv[5], mask, 4) == 4;
        hexout(out, http_ws_frame_header(out, atoi(argv[2]), (int)strtol(argv[3], NULL, 0), (uint64_t)strtoull(argv[4], NULL, 10), masked ? mask : NULL));
        printf("\n");
    } else if (!strcmp(c, "parse")) return cmd_parse(argc, argv);
    else if (!strcmp(c, "fuzz")) return cmd_fuzz(argc, argv);
    else if (!strcmp(c, "utf8")) {
        int st = 0;
        for (int i = 2; i < argc; i++) {
            uint8_t b[4096];
            int n = !strcmp(argv[i], "-") ? 0 : unhex(argv[i], b, sizeof b);
            st = http_ws_utf8(st, b, n < 0 ? 0 : (size_t)n);
            printf("%d%s", st, i + 1 < argc ? " " : "\n");
        }
    } else if (!strcmp(c, "request") && argc == 6) {
        HttpUrl u;
        if (http_url_parse(argv[2], &u)) { printf("bad url\n"); return 1; }
        char buf[8192];
        long n = http_ws_request_build(buf, sizeof buf, &u, argv[3], strcmp(argv[4], "-") ? argv[4] : NULL, strcmp(argv[5], "-") ? argv[5] : NULL, NULL);
        if (n < 0) return 1;
        fwrite(buf, 1, (size_t)n, stdout);
    } else if (!strcmp(c, "check") && argc >= 6) {
        HttpWsAnswer a;
        memset(&a, 0, sizeof a);
        for (int i = 6; i < argc; i++) {
            char name[200];
            const char *colon = strchr(argv[i], ':');
            if (!colon) continue;
            snprintf(name, sizeof name, "%.*s", (int)(colon - argv[i]), argv[i]);
            http_ws_answer_field(&a, name, colon + 1);
        }
        char why[400];
        int rc = http_ws_answer_check(&a, atoi(argv[2]), argv[3], strcmp(argv[4], "-") ? argv[4] : NULL, atoi(argv[5]), why, sizeof why);
        if (rc) printf("fail: %s\n", why);
        else printf("ok\n");
    } else if (!strcmp(c, "protocols") && argc == 3) printf("%d\n", http_ws_protocols_ok(argv[2]));
    else if (!strcmp(c, "client")) return cmd_client(argc, argv);
    else return 2;
    return 0;
}
