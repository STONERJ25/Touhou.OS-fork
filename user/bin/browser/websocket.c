/*
 * A page's WebSockets: the C side of the WebSocket interface (the WHATWG WebSockets standard; the JavaScript half is the prelude's
 * WebSocket class), between the page's natives (N.wsOpen, N.wsSend, N.wsClose, N.wsBuffered in domapi.c) and the connections on
 * their threads (wsconn.c, libhttp's RFC 6455 client).
 *
 * What is checked here, whatever the prelude (which runs in the page's realm and can be rewritten) hands over:
 *   - the URL: ws: or wss: (the prelude maps http: and https: to them), no fragment, one libhttp can use
 *   - mixed content: an https page opens no ws: connection (the standard's Fetch refuses it as blockable mixed content; browsers
 *     throw a SecurityError at once, and so does this one)
 *   - the subprotocols: distinct tokens (RFC 6455 4.1)
 *   - the close code (1000, 3000 to 4999) and the reason (at most 123 bytes of UTF-8)
 *   - the page's budget: wsconn.h's limits (connections, bytes in and out), the script time budget (every event is an entry into
 *     JavaScript, brs_enter), and BRW_EVENTS_PER_TURN events per turn of the window's loop
 * Events go to the prelude's api.wsEvent(id, kind, ...): 1 open (protocol, extensions), 2 message (a string, or an ArrayBuffer),
 * 3 closing (the server's Close frame came), 4 close (code, reason, wasClean, failed, bufferedAmount at the end).
 */
#include "scriptint.h"
#include "urls.h"
#include "wsconn.h"

#include <http.h>
#include <httpws.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

uint32_t brs_ws_open(BrScript *s, const char *url, const char *protocols, char *err, size_t cap) {
    err[0] = 0;
    if (!s->c->ws) { snprintf(err, cap, "this browser has no WebSockets (out of memory at its start)"); return 0; }
    bool ws = !strncasecmp(url, "ws://", 5), wss = !strncasecmp(url, "wss://", 6);
    if (!ws && !wss) { snprintf(err, cap, "SyntaxError: \"%.200s\" is not a ws: or wss: URL", url); return 0; }
    if (strchr(url, '#')) { snprintf(err, cap, "SyntaxError: a WebSocket URL has no fragment (\"%.200s\")", url); return 0; }
    char http_url[BR_MAX_URL + 8];
    HttpUrl u;
    snprintf(http_url, sizeof http_url, "%s%s", wss ? "https" : "http", url + (wss ? 3 : 2));
    if (strlen(url) >= BR_MAX_URL || http_url_parse(http_url, &u) != 0) { snprintf(err, cap, "SyntaxError: \"%.200s\" is not a URL this browser can connect to", url); return 0; }
    if (br_port_blocked(u.port)) { snprintf(err, cap, "SecurityError: port %d belongs to another protocol: a page may not talk to it", u.port); return 0; }
    if (ws && br_url_kind(web_doc_url(s->doc)) == BR_URL_HTTPS) {
        snprintf(err, cap, "SecurityError: %.200s is not secure and the page is https (mixed content): use wss:", url);
        char line[400];
        snprintf(line, sizeof line, "A WebSocket to %.200s was refused: the page is https and the connection would not be (mixed content)", url);
        brs_log(s, 2, line);
        return 0;
    }
    if (!http_ws_protocols_ok(protocols)) { snprintf(err, cap, "SyntaxError: the subprotocols \"%.200s\" are not distinct tokens", protocols); return 0; }
    BrWsRequest rq = { url, protocols && *protocols ? protocols : NULL, s->origin, web_doc_url(s->doc), s->p->gen };
    char why[300];
    uint32_t id = brw_open(s->c->ws, &rq, why, sizeof why);
    if (!id) { snprintf(err, cap, "the browser could not start the connection"); return 0; }
    s->ws_used = true;
    if (why[0]) {                                                    /* (it fails at once: error and close come in the next turn) */
        char line[600];
        snprintf(line, sizeof line, "A WebSocket to %.200s was refused: %s", url, why);
        brs_log(s, 2, line);
    }
    return id;
}

int brs_ws_send(BrScript *s, uint32_t id, bool text, const void *data, size_t n) {
    if (!s->c->ws) return 1;
    int rc = brw_send(s->c->ws, id, text ? HTTP_WS_TEXT : HTTP_WS_BINARY, data, n);
    if (rc < 0) {
        char line[300];
        snprintf(line, sizeof line, "A WebSocket was closed: its page sent more than the %u MiB the browser keeps waiting for the network", BRW_OUT_MAX >> 20);
        brs_log(s, 2, line);
    }
    return rc;
}

bool brs_ws_close(BrScript *s, uint32_t id, int code, const char *reason, char *err, size_t cap) {
    err[0] = 0;
    if (code > 0 && code != 1000 && (code < 3000 || code > 4999)) { snprintf(err, cap, "InvalidAccessError: the close code %d is neither 1000 nor in 3000 to 4999", code); return false; }
    if (reason && strlen(reason) > HTTP_WS_MAX_REASON) { snprintf(err, cap, "SyntaxError: the close reason is longer than 123 bytes of UTF-8"); return false; }
    if (reason && http_ws_utf8(0, (const uint8_t *)reason, strlen(reason)) != 0) { snprintf(err, cap, "SyntaxError: the close reason is not UTF-8"); return false; }
    if (s->c->ws) brw_close(s->c->ws, id, code < 0 ? -1 : code, reason);
    return true;
}

double brs_ws_buffered(BrScript *s, uint32_t id) { return s->c->ws ? (double)brw_buffered(s->c->ws, id) : 0; }

char *brs_ws_test(BrScript *s, const char *url, const char *protocols) {
    char err[600], *out = malloc(700);
    if (!out) return NULL;
    if (!brs_usable(s)) { snprintf(out, 700, "no scripts"); return out; }
    uint32_t id = brs_ws_open(s, url, protocols, err, sizeof err);
    if (id) snprintf(out, 700, "started");
    else snprintf(out, 700, "refused: %s", err);
    return out;
}

static void deliver(BrScript *s, BrWsEvent *e) {
    int mark = brs_enter(s);
    JSContext *ctx = s->ctx;
    JSValue a[7] = { js_number((double)e->id), js_int((int)e->type), JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED };
    switch (e->type) {
    case BRW_EV_OPEN:
        a[2] = js_string(ctx, e->protocol, (size_t)-1);
        a[3] = js_string(ctx, "", 0);
        break;
    case BRW_EV_MESSAGE:
        if (e->opcode == HTTP_WS_TEXT) a[2] = js_string(ctx, (const char *)(e->data ? e->data : (uint8_t *)""), e->len);
        else a[2] = js_new_array_buffer(ctx, e->data, e->len);
        a[3] = js_bool(e->opcode == HTTP_WS_TEXT);
        break;
    case BRW_EV_CLOSING:
        a[2] = js_int(e->code);
        break;
    case BRW_EV_CLOSE:
        a[2] = js_int(e->code);
        a[3] = js_string(ctx, e->reason, (size_t)-1);
        a[4] = js_bool(e->clean);
        a[5] = js_bool(e->failed);
        a[6] = js_number((double)e->buffered);
        break;
    }
    bool bad = false;
    for (int i = 2; i < 7; i++) if (a[i] == JS_EXCEPTION) bad = true;
    if (bad) {                                                       /* (a message larger than the page's memory allows: it is lost) */
        js_take_exception(ctx);
        char line[300];
        snprintf(line, sizeof line, "A WebSocket message of %zu bytes did not fit in the page's memory and was dropped", e->len);
        brs_log(s, 2, line);
    } else {
        JSValue f = js_get_str(ctx, s->api, "wsEvent");
        JSValue r = f == JS_EXCEPTION ? JS_EXCEPTION : js_call(ctx, f, JS_UNDEFINED, 7, a);
        if (r == JS_EXCEPTION) brs_report(s, js_take_exception(ctx));
    }
    brs_leave(s, mark);
}

void brs_ws_pump(BrScript *s) {
    if (!s || !s->ws_used || !s->c->ws || !s->p) return;             /* (a page without WebSockets costs nothing here) */
    BrWsHub *h = s->c->ws;
    if (!brs_usable(s)) {                                            /* scripts are off for the page (or it is gone): its sockets go */
        if (s->ws_used) { brw_release_gen(h, s->p->gen); s->ws_used = false; }
        return;
    }
    brw_settle(h, s->p->gen);                                        /* the event loop's turn: bufferedAmount may go down now */
    uint64_t t0 = brs_mono_ms();
    for (int i = 0; i < BRW_EVENTS_PER_TURN; i++) {
        if (i && brs_mono_ms() - t0 > BRW_SLICE_MS) break;           /* the rest next turn: the window stays alive, and a page whose
                                                                      * handlers take 20 ms each is not stopped for a flood's sake */
        BrWsEvent *e = brw_next_event(h, s->p->gen);
        if (!e) return;
        if (e->type == BRW_EV_CLOSE && e->error[0]) brs_log(s, e->failed ? 2 : 1, e->error);
        if (brs_usable(s)) deliver(s, e);
        brw_event_free(e);
    }
    brl_wake(s->c->loader);                                          /* more are waiting: the next turn takes them */
}

void brs_ws_free_all(BrScript *s) {
    if (s && s->ws_used && s->c && s->c->ws && s->p) brw_release_gen(s->c->ws, s->p->gen);
}
