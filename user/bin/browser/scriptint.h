/*
 * What script.c (the host: runtime, budget, timers, events, the engine's WebScriptHost) and domapi.c (the natives the DOM
 * binding stands on) share. Nothing outside these two files and dom_prelude.h includes it.
 */
#ifndef BROWSER_SCRIPTINT_H
#define BROWSER_SCRIPTINT_H

#include <js.h>

#include "core.h"
#include "script.h"

/* The prototypes a node's wrapper can get, in the order of the array the prelude returns (dom_prelude.h, `protos`). */
enum {
    BRS_P_NODE, BRS_P_DOCUMENT, BRS_P_DOCTYPE, BRS_P_TEXT, BRS_P_COMMENT, BRS_P_FRAGMENT, BRS_P_ELEMENT, BRS_P_HTML,
    BRS_P_INPUT, BRS_P_TEXTAREA, BRS_P_SELECT, BRS_P_OPTION, BRS_P_FORM, BRS_P_ANCHOR, BRS_P_IMAGE, BRS_P_BUTTON,
    BRS_P_SCRIPT, BRS_P_LABEL, BRS_P_COUNT
};

typedef struct BrsTimer { uint32_t id; uint32_t interval; uint64_t due; bool repeat; } BrsTimer;

struct BrScript {
    BrCore *c;
    BrPage *p;
    WebDoc *doc;                     /* the page's document; NULL once it was freed */
    WebScriptHost host;
    JSRuntime *rt;
    JSContext *ctx;
    int node_class;                  /* the host class of node wrappers (opaque: the WebNode) */
    JSValue protos[BRS_P_COUNT];     /* pinned */
    JSValue api;                     /* what the prelude returned (pinned): dispatching, timers, the lifecycle */
    BrsTimer *timers;
    int ntimers, cap_timers;
    uint32_t next_timer;
    uint64_t t0;                     /* the page's time origin (performance.now() = 0), monotonic ms */
    uint64_t deadline;               /* when the running entry into JavaScript is stopped (monotonic ms); 0: nothing runs */
    unsigned budget_ms;
    int depth;                       /* entries into JavaScript on the C stack */
    bool timed_out;                  /* the interrupt stopped a script during this entry */
    bool disabled;                   /* scripts are off for this page */
    bool dialogs_blocked;            /* the person chose "no more dialogs" */
    int inline_count;
    WebNode *current_script;         /* document.currentScript */
    struct BrsFetch { uint32_t id; WebNode *el; } *fetches;   /* scripts that scripts inserted, on their way */
    int nfetches, cap_fetches;
    int observers;                   /* MutationObserver registrations: the engine's mutation records go to the prelude only then */
    char origin[300];                /* the page's origin ("null" for file:, data:, about:) */
    struct BrsNet *net;              /* fetch() and XMLHttpRequest requests in flight */
    int nnet, cap_net;
    uint32_t next_net;
    /* script modules (modules.c) */
    struct BrsMod *mods;             /* every module source asked for: fetched, on its way or failed */
    int nmods, cap_mods;
    struct BrsModJob *jobs;          /* the module scripts of the page, in the order they came */
    int njobs, cap_jobs;
    struct BrsMapEntry *imap;        /* the import map */
    int nimap;
    bool imap_read;
    int inline_modules, boots;
    bool in_graph, graph_missing;    /* a graph is being linked from what was fetched / it asked for something that was not */
    bool dcl_seen, dcl_waiting, load_waiting;
    char hook_err[400];
    struct BrsMutation *muts;        /* the engine's mutation records, kept until its call has returned (review F2) */
    int nmuts, cap_muts;
    bool muts_dropped;
    bool ws_used;                    /* the page opened a WebSocket (websocket.c): its connections close when it goes */
};

typedef struct BrsMutation { int kind; WebNode *target, *added, *removed, *prev, *next; char *attr, *old; } BrsMutation;

/* A page's request (fetch, XMLHttpRequest), as the Fetch standard's main fetch runs it here: checked when it starts, a CORS
 * preflight first when it needs one, the CORS check of the answer, and only the headers the page may see. */
typedef struct BrsNet {
    uint32_t key;                    /* what the page knows the request by */
    uint32_t id;                     /* the loader's request in flight (the preflight's, then the request's) */
    bool preflight;                  /* id is the OPTIONS request of the preflight */
    bool cors;                       /* cross-origin, mode cors: the answer must allow this origin */
    bool opaque;                     /* cross-origin, mode no-cors: the page gets an opaque response */
    bool cookies;                    /* credentials go with it (and must be allowed by the answer) */
    int mode, credentials;           /* as netStart was given them: cors, same-origin, no-cors; omit, same-origin, include */
    bool simple;                     /* a safe method and only CORS-safelisted headers: what needs no preflight anywhere */
    char *url, *method, *headers;    /* kept for the request after its preflight */
    uint8_t *body;
    size_t body_len;
    char *unsafe;                    /* the request's header names the preflight asked for (lower case, comma separated) */
} BrsNet;

#define BRS_NET_MAX 64               /* requests one page may have in flight */
#define BRS_NET_BODIES_MAX (32 << 20) /* ... and the bytes of their bodies together (the browser keeps them outside the page's heap) */
uint32_t brs_net_start(BrScript *s, const char *method, const char *url, const char *headers, const void *body, size_t len, int mode,
                       int credentials, char *err, size_t errcap);
void brs_net_cancel(BrScript *s, uint32_t key);
void brs_net_free_all(BrScript *s);

/* websocket.c: the page's WebSockets (the checks that protect other sites and the browser, then wsconn.c). err says why a call was
 * refused, starting with the DOMException's name when it is one ("SyntaxError: ...", "SecurityError: ...", "InvalidAccessError: ..."). */
uint32_t brs_ws_open(BrScript *s, const char *url, const char *protocols, char *err, size_t cap);
int  brs_ws_send(BrScript *s, uint32_t id, bool text, const void *data, size_t n);   /* 0 queued, 1 not (closing), -1 the page's buffer is full */
bool brs_ws_close(BrScript *s, uint32_t id, int code, const char *reason, char *err, size_t cap);   /* code 0: none; < 0: fail (CONNECTING) */
double brs_ws_buffered(BrScript *s, uint32_t id);
void brs_ws_free_all(BrScript *s);

/* modules.c: <script type=module> */
void brs_module_script(BrScript *s, WebNode *el, const char *source, size_t len, bool inline_text);  /* parser-inserted */
bool brs_module_inserted(BrScript *s, WebNode *el, const char *url, const char *text, size_t len);   /* inserted by a script */
bool brs_module_fetch_done(BrScript *s, uint32_t id, int status, const void *data, size_t len);     /* false: not a module's */
/* Fetch's CORS check of an answer's header fields ("name: value\n" lines) for a request of origin (net.c); why says what failed */
bool brs_cors_ok(const char *headers, const char *origin, bool creds, char *why, size_t cap);
bool brs_modules_hold(BrScript *s, int event);        /* DOMContentLoaded and load wait for the module scripts before them */
char *brs_module_hook(JSContext *ctx, const char *spec, const char *referrer, size_t *len, char **resolved, const char **error, void *opaque);
void brs_import_meta_hook(JSContext *ctx, JSValue meta, const char *name, void *opaque);
void brs_modules_free(BrScript *s);
void brs_modules_run(BrScript *s);                    /* the module scripts whose graphs are here run (after every entry) */
void brs_fire_lifecycle(BrScript *s, int event);      /* (script.c) DOMContentLoaded or load, now */

int brs_add_fetch(BrScript *s, WebNode *el, const char *url);   /* 0 when the loader refused it */
void brs_run_text(BrScript *s, WebNode *el, const char *text, size_t len, const char *name);   /* a script's text, inside an entry */

uint64_t brs_mono_ms(void);
bool brs_usable(const BrScript *s);
int  brs_enter(BrScript *s);                          /* returns the scope mark for brs_leave */
void brs_leave(BrScript *s, int mark);
void brs_report(BrScript *s, JSValue error);          /* an uncaught exception: a line in the log */
void brs_log(BrScript *s, int level, const char *text); /* 0 log, 1 warn, 2 error */
void brs_relayout(BrScript *s);                       /* the page changed: lay it out and paint it again */
int  brs_timer_add(BrScript *s, double delay_ms, bool repeat);   /* returns the id, 0 when there are too many */
void brs_timer_clear(BrScript *s, uint32_t id);

/* domapi.c */
JSValue brs_wrap(BrScript *s, WebNode *n);             /* the node's wrapper (made and pinned on first use), JS_NULL for NULL */
WebNode *brs_unwrap(BrScript *s, JSValue v);           /* NULL when v is no node of this page */
JSValue brs_natives(BrScript *s);                      /* the object of natives the prelude is called with */
int brs_register_class(BrScript *s);

#endif
