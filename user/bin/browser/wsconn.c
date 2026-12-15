/*
 * The browser's WebSocket connections (wsconn.h). One thread per connection: it resolves the name (under the loader's lock for
 * the resolver), connects, and then polls two things, the connection's socket and a pipe through which the window's thread says
 * "there is something for you" (a message to send, a close, the page going away), and lets libhttp (httpws.h, RFC 6455) do the
 * rest. The hub's lock guards everything the two sides share: the records, their command queues, the events, the counters.
 * Lock order: the hub's lock, then the loader's (brl_wake, the jar); never the other way round.
 *
 * A record lives until its thread has ended and the page has taken its CLOSE event (or the page is gone), whichever comes last.
 */
#include "wsconn.h"
#include "urls.h"

#include <http.h>
#include <httpws.h>
#include <tls.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef struct Msg { struct Msg *next; int opcode; size_t len; uint8_t data[]; } Msg;

typedef struct Conn {
    struct Conn *next;
    BrWsHub *h;
    uint32_t id;
    unsigned gen;
    char *url, *http_url, *protocols, *origin, *site;
    int pipefd[2];
    bool thread_done;                /* its thread has ended (or never ran) */
    bool ended;                      /* CLOSE was reported */
    bool close_taken;                /* ... and the page took it */
    bool released;                   /* the page is gone: close with 1001, report nothing */
    bool waiting;                    /* its thread waits for the page to take messages (BRW_IN_MAX) */
    bool dns_held;
    /* from the page */
    Msg *out, *out_tail;
    size_t out_bytes;
    bool close_asked, fail_asked;
    int close_code;
    char close_reason[HTTP_WS_MAX_REASON + 1];
    /* from the thread */
    bool closing;                    /* closing or ended: what is sent now is not queued */
    size_t lib_buffered;             /* in libhttp's queue */
    size_t partial;                  /* the message being put together */
    size_t in_bytes;                 /* messages waiting for the page */
    /* bufferedAmount (WHATWG): sent_total - wire_seen */
    uint64_t sent_total, wire_total, wire_seen;
} Conn;

struct BrWsHub {
    pthread_mutex_t lock;
    BrLoader *l;
    Conn *conns;
    BrWsEvent *head, *tail;
    uint32_t next_id;
    int threads;
    bool dying;
};

static Conn *find(BrWsHub *h, uint32_t id) {
    for (Conn *c = h->conns; c; c = c->next) if (c->id == id) return c;
    return NULL;
}

static void wake_conn(Conn *c) {
    char b = 'x';
    if (c->pipefd[1] >= 0 && write(c->pipefd[1], &b, 1) < 0) { /* a full pipe already says "wake up" */ }
}

static void free_msgs(Conn *c) {
    for (Msg *m = c->out; m;) {
        Msg *n = m->next;
        free(m);
        m = n;
    }
    c->out = c->out_tail = NULL;
    c->out_bytes = 0;
}

static void free_conn(BrWsHub *h, Conn *c) {                         /* (lock held) */
    for (Conn **pp = &h->conns; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    free_msgs(c);
    for (int i = 0; i < 2; i++) if (c->pipefd[i] >= 0) close(c->pipefd[i]);
    free(c->url);
    free(c->http_url);
    free(c->protocols);
    free(c->origin);
    free(c->site);
    free(c);
}

void brw_event_free(BrWsEvent *e) {
    if (!e) return;
    free(e->data);
    free(e);
}

static void destroy(BrWsHub *h) {
    while (h->conns) free_conn(h, h->conns);
    for (BrWsEvent *e = h->head; e;) {
        BrWsEvent *n = e->next;
        brw_event_free(e);
        e = n;
    }
    pthread_mutex_destroy(&h->lock);
    free(h);
}

BrWsHub *brw_new(BrLoader *l) {
    BrWsHub *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    pthread_mutex_init(&h->lock, NULL);
    h->l = l;
    h->next_id = 1;
    return h;
}

static void release_locked(BrWsHub *h, Conn *c) {
    c->released = true;
    c->closing = true;
    free_msgs(c);
    wake_conn(c);
}

static void drop_events_locked(BrWsHub *h, bool (*which)(const BrWsEvent *, unsigned), unsigned gen) {
    BrWsEvent **pp = &h->head, *last = NULL;
    while (*pp) {
        BrWsEvent *e = *pp;
        if (which(e, gen)) { *pp = e->next; brw_event_free(e); }
        else { last = e; pp = &e->next; }
    }
    h->tail = last;
}

static bool any_event(const BrWsEvent *e, unsigned gen) { (void)e; (void)gen; return true; }
static bool gen_event(const BrWsEvent *e, unsigned gen) { return e->gen == gen; }

void brw_free(BrWsHub *h) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->dying = true;
    for (Conn *c = h->conns, *n; c; c = n) {
        n = c->next;
        release_locked(h, c);
        if (c->thread_done) free_conn(h, c);
    }
    drop_events_locked(h, any_event, 0);
    bool now = h->threads == 0;
    pthread_mutex_unlock(&h->lock);
    if (now) destroy(h);                                             /* else the last thread does it */
}

void brw_release_gen(BrWsHub *h, unsigned gen) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    for (Conn *c = h->conns, *n; c; c = n) {
        n = c->next;
        if (c->gen != gen) continue;
        release_locked(h, c);
        if (c->thread_done) free_conn(h, c);
    }
    drop_events_locked(h, gen_event, gen);
    pthread_mutex_unlock(&h->lock);
}

int brw_count(BrWsHub *h, unsigned gen) {
    int n = 0;
    pthread_mutex_lock(&h->lock);
    for (Conn *c = h->conns; c; c = c->next) if (c->gen == gen && !c->ended && !c->released) n++;
    pthread_mutex_unlock(&h->lock);
    return n;
}

/* ---------------------------------------------------------------- events (from the thread) */

static void post(Conn *c, BrWsEvent *e) {
    BrWsHub *h = c->h;
    pthread_mutex_lock(&h->lock);
    if (c->released) {
        pthread_mutex_unlock(&h->lock);
        brw_event_free(e);
        return;
    }
    e->id = c->id;
    e->gen = c->gen;
    e->next = NULL;
    if (h->tail) h->tail->next = e; else h->head = e;
    h->tail = e;
    if (e->type == BRW_EV_MESSAGE) c->in_bytes += e->len;
    if (e->type == BRW_EV_CLOSING) c->closing = true;
    if (e->type == BRW_EV_CLOSE) { c->closing = true; c->ended = true; }
    brl_wake(h->l);                                                  /* (hub lock, then the loader's) */
    pthread_mutex_unlock(&h->lock);
}

static BrWsEvent *new_event(BrWsEventType t) {
    BrWsEvent *e = calloc(1, sizeof *e);
    if (e) e->type = t;
    return e;
}

static void post_close(Conn *c, int code, const char *reason, bool clean, bool failed, const char *why) {
    BrWsEvent *e = new_event(BRW_EV_CLOSE);
    if (!e) {                                                        /* (the page must still learn that it ended) */
        pthread_mutex_lock(&c->h->lock);
        c->ended = c->closing = true;
        pthread_mutex_unlock(&c->h->lock);
        return;
    }
    e->code = code;
    snprintf(e->reason, sizeof e->reason, "%s", reason ? reason : "");
    e->clean = clean;
    e->failed = failed;
    if (why && *why) snprintf(e->error, sizeof e->error, "WebSocket connection to '%.200s' %s: %s", c->url, failed ? "failed" : "closed uncleanly", why);
    post(c, e);
}

static void t_open(void *ctx, const HttpWsResult *r) {
    BrWsEvent *e = new_event(BRW_EV_OPEN);
    if (!e) return;
    snprintf(e->protocol, sizeof e->protocol, "%s", r->protocol);
    post(ctx, e);
}

static int t_message(void *ctx, int opcode, uint8_t *data, size_t n) {
    BrWsEvent *e = new_event(BRW_EV_MESSAGE);
    if (!e) return -1;
    e->opcode = opcode;
    e->data = data;                                                  /* (taken: the page frees it with the event) */
    e->len = n;
    post(ctx, e);
    return 1;
}

static void t_closing(void *ctx, int code, const char *reason) {
    BrWsEvent *e = new_event(BRW_EV_CLOSING);
    if (!e) return;
    e->code = code;
    snprintf(e->reason, sizeof e->reason, "%s", reason);
    post(ctx, e);
}

static void t_close(void *ctx, const HttpWsResult *r) {
    post_close(ctx, r->close_code, r->close_reason, r->clean != 0, r->failed != 0, r->clean ? "" : r->error_text[0] ? r->error_text : "the connection ended without a closing handshake");
}

static void t_event(void *ctx, const char *line) {
    Conn *c = ctx;
    if (c->dns_held && !strncmp(line, "connecting to ", 14)) { c->dns_held = false; brl_dns_unlock(); }   /* the name lookup is over */
}

static int t_header(void *ctx, const char *name, const char *value) {
    Conn *c = ctx;
    if (strcasecmp(name, "Set-Cookie")) return 0;
    pthread_mutex_lock(&c->h->lock);
    if (!c->released) brl_cookie_response(c->h->l, c->http_url, c->site, value);   /* (the loader is alive while the page is) */
    pthread_mutex_unlock(&c->h->lock);
    return 0;
}

/* $BROWSER_TIMEOUT_MS (a knob of the tests, as the loader's) or the default */
static int knob(const char *name, int def) {
    const char *e = getenv(name);
    int v = e ? atoi(e) : 0;
    return v > 0 ? v : def;
}

/* ---------------------------------------------------------------- the thread */

static void *conn_thread(void *arg) {
    Conn *c = arg;
    BrWsHub *h = c->h;
    char cookie[4096] = "", extra[4200] = "", err[300] = "";
    const TlsTrust *trust = NULL;
    HttpWs *w = NULL;
    pthread_mutex_lock(&h->lock);
    bool gone = c->released;
    if (!gone) brl_cookie_request(h->l, c->http_url, c->site, cookie, sizeof cookie);
    pthread_mutex_unlock(&h->lock);
    if (gone) goto done;
    if (cookie[0]) snprintf(extra, sizeof extra, "Cookie: %s\r\n", cookie);
    if (!strncasecmp(c->url, "wss:", 4) && !(trust = brl_trust(err, sizeof err))) {
        post_close(c, HTTP_WS_ABNORMAL, "", false, true, err);
        goto done;
    }
    TlsConfig tc;
    memset(&tc, 0, sizeof tc);
    tc.trust = trust;
    HttpWsOptions o;
    memset(&o, 0, sizeof o);
    o.tls = trust ? &tc : NULL;
    o.origin = c->origin;
    o.protocols = c->protocols;
    o.require_protocol = 1;                                          /* WHATWG: a list offered, one chosen */
    o.extra_headers = extra[0] ? extra : NULL;
    o.connect_timeout_ms = knob("BROWSER_TIMEOUT_MS", BR_TIMEOUT_MS);
    o.handshake_timeout_ms = knob("BROWSER_TIMEOUT_MS", 30000);
    o.close_timeout_ms = knob("BROWSER_WS_CLOSE_MS", BRW_CLOSE_MS);
    o.max_message = BRW_MAX_MESSAGE;
    o.on_event = t_event;
    o.on_header = t_header;
    o.on_open = t_open;
    o.on_message = t_message;
    o.on_closing = t_closing;
    o.on_close = t_close;
    o.ctx = c;
    HttpWsResult r;
    brl_dns_lock();
    c->dns_held = true;
    w = http_ws_open(c->url, &o, &r);
    if (c->dns_held) { c->dns_held = false; brl_dns_unlock(); }
    if (!w) {
        post_close(c, HTTP_WS_ABNORMAL, "", false, true, r.error_text);
        goto done;
    }
    bool released_seen = false;
    for (;;) {
        /* what the page asked for */
        pthread_mutex_lock(&h->lock);
        Msg *list = c->out;
        c->out = c->out_tail = NULL;
        size_t list_bytes = c->out_bytes;
        bool close_asked = c->close_asked, fail_asked = c->fail_asked, released = c->released;
        int code = c->close_code;
        char reason[HTTP_WS_MAX_REASON + 1];
        snprintf(reason, sizeof reason, "%s", c->close_reason);
        c->close_asked = c->fail_asked = false;
        size_t page_in = 0;
        bool queued = false;
        for (Conn *k = h->conns; k; k = k->next)
            if (k->gen == c->gen && !k->released) { page_in += k->in_bytes + k->partial; if (k->in_bytes) queued = true; }
        c->lib_buffered += list_bytes;                               /* (they move into libhttp's queue below; the page's total stays right) */
        c->out_bytes = 0;
        c->waiting = page_in >= BRW_IN_MAX;                          /* (brw_next_event wakes it when the page takes a message) */
        pthread_mutex_unlock(&h->lock);
        for (Msg *m = list; m;) {
            Msg *n = m->next;
            http_ws_send(w, m->opcode, m->data, m->len);           /* (refused when closing: those never go, and stay in bufferedAmount) */
            free(m);
            m = n;
        }
        if (fail_asked) http_ws_fail(w, 0, "the page's WebSocket buffer is full (it sent more than the browser keeps for it)");
        if (close_asked) {
            if (code < 0) http_ws_fail(w, 0, "the page closed the WebSocket before it was open");
            else http_ws_close(w, code, reason[0] ? reason : NULL);
        }
        if (released && !released_seen) { released_seen = true; http_ws_close(w, HTTP_WS_GOING_AWAY, NULL); }
        int st = http_ws_state(w);
        if (st != HTTP_WS_CLOSED) {
            /* the page's budget for what came in and was not taken yet (the handshake's answer is read whatever it is) */
            bool can_read = st == HTTP_WS_CONNECTING || page_in < BRW_IN_MAX;
            size_t max_read = page_in < BRW_IN_MAX ? BRW_IN_MAX - page_in : 1;
            if (max_read > (256u << 10)) max_read = 256u << 10;
            if (!can_read && !queued && http_ws_partial(w) > 0) {
                http_ws_fail(w, HTTP_WS_TOO_BIG, "the page's WebSocket messages together are larger than the browser keeps for it");
                st = http_ws_state(w);
            } else {
                short ev = http_ws_poll_events(w);
                if (!can_read) ev &= (short)~POLLIN;
                struct pollfd p[2] = { { http_ws_fd(w), ev, 0 }, { c->pipefd[0], POLLIN, 0 } };
                int t = http_ws_timeout(w);
                if (can_read && http_ws_ready(w)) t = 0;
                if (!can_read && (t < 0 || t > 200)) t = 200;          /* (the page takes messages: brw_next_event wakes us too) */
                int nfd = ev ? 2 : 1;
                struct pollfd *pp = ev ? p : &p[1];
                if (poll(pp, (nfds_t)nfd, t) < 0 && errno != EINTR) {
                    http_ws_fail(w, 0, "waiting for the socket failed");
                } else {
                    char buf[64];
                    if (p[1].revents & POLLIN) while (read(c->pipefd[0], buf, sizeof buf) > 0) { }
                    short re = ev ? p[0].revents : 0;
                    st = http_ws_service(w, can_read && (re & (POLLIN | POLLHUP | POLLERR)), (re & POLLOUT) != 0, max_read);
                }
            }
        }
        pthread_mutex_lock(&h->lock);
        c->lib_buffered = st == HTTP_WS_CLOSED ? 0 : http_ws_buffered(w);
        c->partial = st == HTTP_WS_CLOSED ? 0 : http_ws_partial(w);
        c->wire_total = http_ws_written(w);
        if (st == HTTP_WS_CLOSED) c->closing = true;
        pthread_mutex_unlock(&h->lock);
        if (st == HTTP_WS_CLOSED) break;
    }
done:
    if (w) http_ws_free(w);
    pthread_mutex_lock(&h->lock);
    c->thread_done = true;
    if (!c->ended && !c->released) {                                 /* (cannot happen: CLOSE is always posted; kept honest anyway) */
        c->ended = true;
    }
    if (c->released || c->close_taken) free_conn(h, c);
    bool last = --h->threads == 0 && h->dying;
    pthread_mutex_unlock(&h->lock);
    if (last) destroy(h);
    return NULL;
}

/* ---------------------------------------------------------------- the page's side */

static char *http_form(const char *url) {                            /* ws://x -> http://x, wss://x -> https://x */
    bool secure = !strncasecmp(url, "wss:", 4);
    const char *rest = url + (secure ? 3 : 2);
    size_t n = strlen(rest) + 8;
    char *s = malloc(n);
    if (s) snprintf(s, n, "%s%s", secure ? "https" : "http", rest);
    return s;
}

uint32_t brw_open(BrWsHub *h, const BrWsRequest *rq, char *why, size_t cap) {
    if (why && cap) why[0] = 0;
    Conn *c = calloc(1, sizeof *c);
    if (!c) return 0;
    c->h = h;
    c->gen = rq->gen;
    c->pipefd[0] = c->pipefd[1] = -1;
    c->url = strdup(rq->url);
    c->http_url = http_form(rq->url);
    c->protocols = rq->protocols && *rq->protocols ? strdup(rq->protocols) : NULL;
    c->origin = rq->origin ? strdup(rq->origin) : NULL;
    c->site = rq->site ? strdup(rq->site) : NULL;
    bool ok = c->url && c->http_url && (!rq->protocols || !*rq->protocols || c->protocols) && (!rq->origin || c->origin) && (!rq->site || c->site);
    pthread_mutex_lock(&h->lock);
    c->id = h->next_id++;
    if (!h->next_id) h->next_id = 1;
    c->next = h->conns;
    h->conns = c;
    int open = 0;
    for (Conn *k = h->conns; k; k = k->next) if (k->gen == c->gen && k != c && !k->ended && !k->released) open++;
    char reason[200] = "";
    if (!ok) snprintf(reason, sizeof reason, "out of memory");
    else if (open >= BRW_PER_PAGE) snprintf(reason, sizeof reason, "the page has %d WebSockets open already (the browser's limit)", BRW_PER_PAGE);
    else if (h->threads >= BRW_THREADS) snprintf(reason, sizeof reason, "the browser has %d WebSocket connections running already (pages that went leave theirs to close)", BRW_THREADS);
    else if (pipe(c->pipefd) != 0) snprintf(reason, sizeof reason, "no pipe for its thread (%s)", strerror(errno));
    if (!reason[0]) {
        for (int i = 0; i < 2; i++) fcntl(c->pipefd[i], F_SETFL, fcntl(c->pipefd[i], F_GETFL, 0) | O_NONBLOCK);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 1u << 20);                  /* TLS handshakes with big keys use a lot of stack (as the loader's) */
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t t;
        h->threads++;
        int rc = pthread_create(&t, &attr, conn_thread, c);
        pthread_attr_destroy(&attr);
        if (rc != 0) { h->threads--; snprintf(reason, sizeof reason, "no thread for it (%s)", strerror(rc)); }
    }
    uint32_t id = c->id;
    if (reason[0]) {                                                 /* failed at once: its CLOSE says so */
        c->thread_done = true;
        pthread_mutex_unlock(&h->lock);
        if (why && cap) snprintf(why, cap, "%s", reason);
        post_close(c, HTTP_WS_ABNORMAL, "", false, true, reason);
        return id;
    }
    pthread_mutex_unlock(&h->lock);
    return id;
}

int brw_send(BrWsHub *h, uint32_t id, int opcode, const void *data, size_t n) {
    Msg *m = malloc(sizeof *m + (n ? n : 1));
    if (m) {
        m->next = NULL;
        m->opcode = opcode;
        m->len = n;
        if (n) memcpy(m->data, data, n);
    }
    pthread_mutex_lock(&h->lock);
    Conn *c = find(h, id);
    int rc = 1;
    if (c) c->sent_total += n;                                       /* (bufferedAmount grows whatever becomes of them) */
    if (c && !c->closing && !c->ended && !c->released) {
        size_t page_out = 0;
        for (Conn *k = h->conns; k; k = k->next) if (k->gen == c->gen && !k->ended && !k->released) page_out += k->out_bytes + k->lib_buffered;
        if (!m || page_out + n > BRW_OUT_MAX) {                      /* WHATWG: flag the WebSocket as full and close the connection */
            c->fail_asked = true;
            c->closing = true;
            wake_conn(c);
            rc = -1;
        } else {
            if (c->out_tail) c->out_tail->next = m; else c->out = m;
            c->out_tail = m;
            c->out_bytes += n;
            m = NULL;
            wake_conn(c);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&h->lock);
    free(m);
    return rc;
}

void brw_close(BrWsHub *h, uint32_t id, int code, const char *reason) {
    pthread_mutex_lock(&h->lock);
    Conn *c = find(h, id);
    if (c && !c->released && !c->ended) {
        c->close_asked = true;
        c->close_code = code;
        snprintf(c->close_reason, sizeof c->close_reason, "%s", reason ? reason : "");
        c->closing = true;
        wake_conn(c);
    }
    pthread_mutex_unlock(&h->lock);
}

uint64_t brw_buffered(BrWsHub *h, uint32_t id) {
    pthread_mutex_lock(&h->lock);
    Conn *c = find(h, id);
    uint64_t v = c && c->sent_total > c->wire_seen ? c->sent_total - c->wire_seen : 0;
    pthread_mutex_unlock(&h->lock);
    return v;
}

void brw_settle(BrWsHub *h, unsigned gen) {
    pthread_mutex_lock(&h->lock);
    for (Conn *c = h->conns; c; c = c->next) if (c->gen == gen) c->wire_seen = c->wire_total;
    pthread_mutex_unlock(&h->lock);
}

bool brw_pending(BrWsHub *h) {
    pthread_mutex_lock(&h->lock);
    bool any = h->head != NULL;
    pthread_mutex_unlock(&h->lock);
    return any;
}

BrWsEvent *brw_next_event(BrWsHub *h, unsigned gen) {
    pthread_mutex_lock(&h->lock);
    BrWsEvent **pp = &h->head, *prev = NULL, *e = NULL;
    for (; *pp; prev = *pp, pp = &(*pp)->next)
        if ((*pp)->gen == gen) { e = *pp; break; }
    if (e) {
        *pp = e->next;
        if (h->tail == e) h->tail = prev;
        e->next = NULL;
        Conn *c = find(h, e->id);
        if (c && e->type == BRW_EV_MESSAGE) {
            c->in_bytes -= e->len;
            for (Conn *k = h->conns; k; k = k->next) if (k->gen == gen && k->waiting) { k->waiting = false; wake_conn(k); }   /* room again */
        }
        if (c && e->type == BRW_EV_CLOSE) {
            e->buffered = c->sent_total > c->wire_total ? c->sent_total - c->wire_total : 0;   /* (the page keeps it: the record goes) */
            c->close_taken = true;
            if (c->thread_done) free_conn(h, c);
        }
    }
    pthread_mutex_unlock(&h->lock);
    return e;
}
