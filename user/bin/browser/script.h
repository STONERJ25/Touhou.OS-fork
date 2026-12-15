/*
 * Scripts in Kyouko's browser: Kosuzu (user/lib/js, docs/JS.md) bound to Hatate's documents (user/lib/web, docs/WEB.md).
 *
 * Every HTML page the browser loads from the network or a file gets a BrScript: a Kosuzu runtime and realm of its own whose
 * global object is the page's `window`, a WebScriptHost the engine calls for parser-inserted scripts and the page's lifecycle,
 * and the DOM binding (domapi.c in C, dom_prelude.h in JavaScript). Generated pages (errors, about:) and text and picture
 * pages run no scripts. The runtime lives as long as the document: when the page goes, everything its scripts made goes with it.
 *
 * What a page's scripts can never do to the browser (docs/BROWSER.md "Scripts"):
 *   - run for ever: every entry into JavaScript (a script, an event handler, a timer) has a time budget (BR_SCRIPT_BUDGET_MS,
 *     $BROWSER_SCRIPT_MS for tests); past it the engine's interrupt stops the script, which no try/catch can catch, the browser's
 *     log and status line say so and scripts are off for the rest of that page (its timers and handlers no longer run)
 *   - take all the memory: the runtime has a limit (BR_SCRIPT_MEMORY); past it the script gets a RangeError it may catch
 *   - free the page under itself: a navigation a script causes (a link it clicks, a form it submits) is carried out after the
 *     script has returned (core.c, brc_navigate)
 *   - throw past the browser: an uncaught exception is a line in the log ("Uncaught TypeError: ... at file:line") and nothing else
 *
 * The browser's log is its standard output (main.c) and a ring of the last lines in the core (brc_console_line), where
 * console.log and the errors go.
 */
#ifndef BROWSER_SCRIPT_H
#define BROWSER_SCRIPT_H

#include <stdbool.h>
#include <stdint.h>
#include <web.h>

typedef struct BrCore BrCore;
typedef struct BrPage BrPage;
typedef struct BrScript BrScript;

#define BR_SCRIPT_BUDGET_MS 5000          /* one entry into JavaScript (a script, a handler, a timer) */
#define BR_SCRIPT_MEMORY    (64u << 20)   /* the page's JavaScript heap */
#define BR_SCRIPT_TIMERS    10000         /* timers a page may have waiting at once */

/* Makes the scripting of a page whose document is about to be created; NULL when the runtime cannot be had (the page then
 * runs without scripts). brs_host() is what goes into WebConfig.scripts. */
BrScript *brs_new(BrCore *c, BrPage *p);
const WebScriptHost *brs_host(BrScript *s);
void brs_attach(BrScript *s, WebDoc *doc);          /* the document exists: the binding's `document` */
void brs_free(BrScript *s);                         /* after web_doc_free (which detaches it), or instead of it */
bool brs_active(const BrScript *s);                 /* scripts still run on this page */

/* Events from the browser (input.c, forms.c, core.c). Each returns true when the default action may go ahead (no handler
 * called preventDefault); with s NULL or scripts off they return true at once. Coordinates are viewport CSS pixels. */
bool brs_mouse(BrScript *s, WebNode *target, const char *type, int x, int y, int button, int detail, uint8_t mods);
bool brs_key(BrScript *s, WebNode *target, const char *type, uint8_t code, uint8_t mods, uint32_t ch);
bool brs_event(BrScript *s, WebNode *target, const char *type, bool bubbles, bool cancelable);
void brs_run_url(BrScript *s, const char *url);     /* a javascript: URL that was followed */
/* The history moved within the document (core.c): popstate at the window with the entry's state (JSON or NULL), hashchange
 * with the old and the new URL when the fragment changed. */
void brs_popstate(BrScript *s, const char *state_json);
/* the engine's mutation records of changes the core made (outside a script), handed to the page's MutationObservers (brc_pump) */
void brs_flush_mutations(BrScript *s);
void brs_hashchange(BrScript *s, const char *old_url, const char *new_url);

/* A fetch the core finished: when it is a script that a script inserted (document.createElement("script"), src, appendChild),
 * it runs now and its element gets load (or error); returns false for the engine's own fetches. */
bool brs_fetch_done(BrScript *s, uint32_t id, int status, const void *data, size_t len);
/* Whether HTML's rules refuse a module script's answer (a 2xx status, a JavaScript MIME type, the CORS check for another origin's
 * module); why says what refused it. For <script type=module src>, whose bytes the engine asked for (modules.c). */
struct BrResult;
bool brs_module_refused(BrScript *s, const char *url, const struct BrResult *r, const char *headers, char *why, size_t cap);
/* A page's fetch() or XMLHttpRequest that the loader finished (BR_F_FETCH): its preflight's next step, or the answer for the page. */
void brs_net_done(BrScript *s, uint32_t id);
/* The page's WebSocket events that came (websocket.c): open, message, closing, close, in order, at most BRW_EVENTS_PER_TURN a turn */
void brs_ws_pump(BrScript *s);
/* For the tests (browsertool's `wsopen`): what N.wsOpen's C checks make of what a page that rewrote the prelude could hand them:
 * "started" or "refused: why" (malloc'd); a started connection runs as the page's. */
char *brs_ws_test(BrScript *s, const char *url, const char *protocols);

/* Timers and animation frames: runs the ones that are due; returns the milliseconds until the next one (-1: none). */
int brs_run_timers(BrScript *s, uint64_t now_ms);
int brs_timer_wait(const BrScript *s, uint64_t now_ms);

/* For the tests (browsertool's `js` command): evaluates code in the page as a script; returns its result as text (malloc'd),
 * "Uncaught ..." for an exception. */
char *brs_eval(BrScript *s, const char *code);
/* For the tests (browsertool's `netstart`): a page's request started with the arguments a page that rewrote the prelude could hand
 * N.netStart (the C checks alone); "started" or "refused: why" (malloc'd). */
char *brs_net_test(BrScript *s, const char *method, const char *url, const char *headers, const char *body, int mode, int credentials);

#endif
