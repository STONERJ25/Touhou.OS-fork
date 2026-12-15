/*
 * The browser's WebSocket connections (wsconn.c): each one on a thread of its own, with libhttp's client (httpws.h) doing the
 * protocol, and nothing but plain data crossing to the thread that owns the pages. A page's WebSocket API (websocket.c, the
 * prelude's WebSocket class) asks for a connection, sends, closes; the events (open, message, closing, close) come back in order
 * through brw_next_event, and the loader's wake-up pipe (brl_wake) tells the window that some are there.
 *
 *   BrWsHub *h = brw_new(loader);
 *   uint32_t id = brw_open(h, &request, why, sizeof why);   // the thread resolves, connects, runs TLS for wss: and the handshake
 *   brw_send(h, id, HTTP_WS_TEXT, "hi", 2);
 *   ... on the wake-up: BrWsEvent *e; while ((e = brw_next_event(h, gen))) { ...; brw_event_free(e); }
 *
 * What a page can make the browser hold is bounded per page (its generation): BRW_PER_PAGE connections that have not ended (and
 * BRW_THREADS threads in the whole browser: a page that goes leaves its threads to end a connection attempt or a closing handshake),
 * BRW_OUT_MAX bytes of messages waiting to go out (a send past it closes that WebSocket, flagged full: WHATWG), and BRW_IN_MAX bytes
 * of messages that arrived or are being put together and that the page has not taken yet: while the page is past it the threads
 * stop reading (TCP slows the servers down), and when only unfinished messages fill it, the connection that would need more is
 * failed with 1009. A message is at most BRW_MAX_MESSAGE bytes (1009 past it).
 *
 * Cookies: the handshake carries the jar's cookies for its URL (as http: or https:, HttpOnly ones included: it is an HTTP request)
 * by the rules a page's subresource follows (SameSite against the page's site), and the answer's Set-Cookie fields go into the jar.
 */
#ifndef BROWSER_WSCONN_H
#define BROWSER_WSCONN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "loader.h"

#define BRW_PER_PAGE      16                 /* connections of one page that have not ended */
#define BRW_THREADS       64                 /* connection threads alive in the browser, those of pages that are gone included */
#define BRW_MAX_MESSAGE   (8u << 20)         /* one incoming message */
#define BRW_IN_MAX        (32u << 20)        /* incoming bytes a page has not taken yet (whole messages and the ones being put together) */
#define BRW_OUT_MAX       (16u << 20)        /* outgoing bytes not yet on the wire, for a page's connections together */
#define BRW_CLOSE_MS      5000               /* the closing handshake, at most */
#define BRW_EVENTS_PER_TURN 256              /* events one turn of the window's loop hands a page (the rest wait for the next) */
#define BRW_SLICE_MS      100                /* ... and at most this long (the page's time budget is the turn's: 5 s) */

typedef struct BrWsHub BrWsHub;

typedef enum { BRW_EV_OPEN = 1, BRW_EV_MESSAGE, BRW_EV_CLOSING, BRW_EV_CLOSE } BrWsEventType;

typedef struct BrWsEvent {
    struct BrWsEvent *next;
    BrWsEventType type;
    uint32_t id;
    unsigned gen;
    int opcode;                      /* MESSAGE: HTTP_WS_TEXT or HTTP_WS_BINARY */
    uint8_t *data;                   /* MESSAGE: its bytes (UTF-8 for text), with a NUL after them */
    size_t len;
    char protocol[128];              /* OPEN: the subprotocol the server chose ("" none) */
    int code;                        /* CLOSING, CLOSE: the server's code (1005: none in its Close frame; CLOSE: 1006 when none came) */
    char reason[124];
    bool clean, failed;              /* CLOSE: the closing handshake was completed; the connection was failed (an error event first) */
    char error[400];                 /* CLOSE: why it failed or ended uncleanly (for the log) */
    uint64_t buffered;               /* CLOSE: bufferedAmount as the connection ended (what never went stays in it) */
} BrWsEvent;

typedef struct BrWsRequest {
    const char *url;                 /* ws:// or wss:// */
    const char *protocols;           /* "a, b" or NULL */
    const char *origin;              /* the page's origin: the Origin header */
    const char *site;                /* the page's URL: SameSite for the cookies */
    unsigned gen;                    /* the page */
} BrWsRequest;

BrWsHub *brw_new(BrLoader *l);
/* The browser ends: every connection closes (1001) on its own thread, which then ends; nothing is reported any more. */
void brw_free(BrWsHub *h);
/* A connection for a page: its id (> 0). When the page has BRW_PER_PAGE already (or a thread cannot be had), the id comes with a
 * CLOSE event that says so (failed), as if the connection had failed at once; *why (may be NULL) gets the sentence. */
uint32_t brw_open(BrWsHub *h, const BrWsRequest *rq, char *why, size_t cap);
/* Queues a message. 0; 1 when it was not sent because the connection is closing or has ended (the bytes still count for the
 * page's bufferedAmount); -1 when the page's outgoing bytes would pass BRW_OUT_MAX (the connection is then failed: flagged full). */
int  brw_send(BrWsHub *h, uint32_t id, int opcode, const void *data, size_t n);
/* Starts the closing handshake with code (0: a Close frame without a body) and reason; code < 0 fails a connection that is still
 * connecting (WHATWG close() while CONNECTING). */
void brw_close(BrWsHub *h, uint32_t id, int code, const char *reason);
/* What the page's bufferedAmount says: bytes sent through brw_send (also those after the close) less those on the wire as of the
 * last call of brw_settle for that page. */
uint64_t brw_buffered(BrWsHub *h, uint32_t id);
void brw_settle(BrWsHub *h, unsigned gen);          /* the event loop's turn: bufferedAmount may go down now */
/* The page is gone: its connections close with 1001 (Going Away) and report nothing more. */
void brw_release_gen(BrWsHub *h, unsigned gen);
int  brw_count(BrWsHub *h, unsigned gen);           /* connections of the page that have not ended */
/* The next event of the page (in the order they happened), or NULL. free it with brw_event_free. Events of other generations are
 * dropped on the way. */
BrWsEvent *brw_next_event(BrWsHub *h, unsigned gen);
bool brw_pending(BrWsHub *h);                        /* events are waiting */
void brw_event_free(BrWsEvent *e);

#endif
