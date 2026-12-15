/*
 * The browser core: everything between the window and the engine that does not need the window toolkit.
 *
 *   - navigation: addresses, history (back, forward, reload, stop), fragments, the page's lifecycle from the first byte to the last
 *   - loading: the main resource and the engine's subresource requests through the loader (loader.h), progressive parsing, the
 *     treatment of each kind of content (pages, plain text, pictures, things the browser cannot show), error pages (errpage.c)
 *   - rendering: layout for the viewport, the display list through the painter (paint.h), scrolling
 *   - interaction: pointer, wheel and keys in terms of plain numbers (input.c), text selection, copying, find in page, links, forms
 *     with text editing, check boxes, radio buttons and drop-downs (forms.c)
 *
 * The window code (main.c) turns toolkit events into calls here and shows what comes back. Because nothing in here includes the
 * toolkit, tests/host/browsertool.c can run a whole session (open a page, click, type, take a picture) on the host.
 *
 * Scripts: start_document() is the single place that gives the engine a WebScriptHost: an HTML page gets a BrScript (script.h,
 * Kosuzu bound to the document) unless scripting is off (brc_set_scripting, `browser --no-js`); generated, text and picture pages
 * run none. The core hands the page's scripts its events (input.c, forms.c), runs their timers from brc_pump, and carries out
 * the navigations they cause only once they have returned (brc_navigate).
 */
#ifndef BROWSER_CORE_H
#define BROWSER_CORE_H

#include <web.h>

#include "browser.h"
#include "fonts.h"
#include "loader.h"
#include "paint.h"
#include "script.h"
#include "wsconn.h"

#define BR_HIST_MAX 100
#define BR_CONSOLE_LINES 256                                     /* the log lines the core keeps (brc_console_line) */
#define BR_LOG_LINE_MAX 4096                                     /* a log line is cut there: the 256 kept hold at most 1 MiB (review F12) */

typedef struct BrHost {
    void *user;
    void (*invalidate)(void *user);                              /* something changed that needs a frame */
    void (*clipboard)(void *user, const char *text, size_t len); /* copied text for the system clipboard */
    /* A line of the browser's log: what the page's scripts print (console.log) and their errors; level 0 log, 1 warning,
     * 2 error. May be NULL (the core keeps the last lines anyway). */
    void (*log)(void *user, int level, const char *line);
    /* alert(): show the text in a dialog and return when the person closed it; return 1 when they asked for no more dialogs
     * from this page. May be NULL (the alert is only logged). */
    int (*alert)(void *user, const char *text);
    /* confirm(): the same with OK and Cancel; returns 1 for OK, 0 for Cancel, 2 for "no more dialogs". May be NULL (then the page
     * gets false, and a line in the log). */
    int (*confirm)(void *user, const char *text);
    /* An <input type=file> of the page with generation `gen` was clicked: let the person choose a file, then (now or later)
     * call brc_file_chosen with the same gen and input. May be NULL (file inputs then stay empty). */
    void (*choose_file)(void *user, unsigned gen, WebNode *input);
} BrHost;

typedef enum { BR_NAV_LINK, BR_NAV_BACK, BR_NAV_FORWARD, BR_NAV_RELOAD, BR_NAV_REPLACE } BrNav;
typedef enum { BR_PG_EMPTY, BR_PG_LOADING, BR_PG_DONE, BR_PG_FAILED } BrPageState;
typedef enum { BR_PK_NONE, BR_PK_HTML, BR_PK_TEXT, BR_PK_IMAGE, BR_PK_GENERATED } BrPageKind;

/* A session history entry (HTML 7.4.1). Entries that one document made (a fragment navigation, history.pushState) carry its
 * generation in `doc`: going back and forth between them stays in that document (popstate, hashchange) instead of loading. */
typedef struct BrHist {
    char url[BR_MAX_URL];
    int scroll_y;
    unsigned doc;                    /* the generation of the document the entry belongs to; 0 until it is shown */
    char *state;                     /* history.pushState's state as JSON (malloc'd), or NULL */
} BrHist;

typedef struct BrDropdown {
    WebNode *select;
    BrRect box;                      /* the control in viewport pixels (device) */
    int n, sel, hover;
    char **labels;
    WebFontHandle font;
} BrDropdown;

typedef struct BrPage {
    unsigned gen;                    /* the generation the loader labels its fetches with */
    BrPageState state;
    BrPageKind kind;
    char req_url[BR_MAX_URL];        /* what was asked for */
    char url[BR_MAX_URL];            /* the document's address (after redirects) */
    char title[256];
    bool title_from_doc;             /* title is the document's <title> (not the address) */
    WebDoc *doc;
    uint32_t main_id;                /* the loader's id of the main resource, 0 when finished or none */
    char charset[64];
    BrResult res;                    /* what is known about the main fetch */
    bool main_done;
    bool truncated;
    uint8_t *body;                   /* for pictures: the bytes, until the document that shows them exists */
    size_t body_len, body_cap;
    int nsub, sub_done;              /* subresource requests made and finished */
    uint64_t bytes;                  /* main resource bytes so far */
    /* the view */
    int scroll_x, scroll_y;          /* CSS px */
    char fragment[256];              /* scroll here when layout allows */
    bool want_fragment;
    int restore_y;                   /* scroll to this when loaded (history), -1 none */
    uint64_t last_paint_ms;
    /* pointer */
    WebNode *hover;
    int cursor;
    char hover_url[BR_MAX_URL];
    bool pressed;                    /* the left button went down in the page */
    int press_x, press_y;            /* viewport px */
    bool dragged;
    WebNode *press_node, *press_link, *press_control;
    WebNode *sel_anchor;
    int sel_anchor_off;
    /* forms */
    WebNode *focus;                  /* the text control being edited */
    size_t caret, anchor;
    int field_scroll;                /* device px */
    uint64_t caret_t0;
    BrDropdown dd;
    bool dd_open;
    /* find in page */
    char find_text[128];
    int find_count, find_index;
    /* the document that image pages show: the one resource we already have */
    uint8_t *prefetch;
    size_t prefetch_len;
    char prefetch_url[BR_MAX_URL];
    bool layout_dirty;
    bool mem_noted;                  /* the memory limit was reached and the status line said so */
    /* scripts */
    BrScript *script;                /* the page's scripting, NULL when it runs none */
    char *focus_value;               /* the focused field's value when it got the focus (a change event at the blur) */
    int press_clicks;                /* 1, 2 (double click), 3 */
    char *hstate;                    /* history.state of the entry the document shows (JSON, malloc'd), or NULL */
    unsigned hversion;               /* counts the changes of hstate (the prelude keeps the parsed state until it changes) */
    char *hc_old, *hc_new;           /* a hashchange event waiting for brc_pump: the old and the new URL */
    uint64_t hist_window_ms;         /* pushState/replaceState calls in the last 10 s: a page may make 200 */
    int hist_calls;
    struct BrChosen { WebNode *input; char *path; unsigned version; } *chosen;   /* the files chosen for <input type=file> */
    int nchosen;
    bool by_page;                    /* loaded because a page asked (a script, a click or form on it), not the person (review F9) */
} BrPage;

typedef struct BrCore {
    BrHost host;
    BrFonts *fonts;
    BrPainter *painter;
    BrLoader *loader;
    BrWsHub *ws;                     /* the pages' WebSocket connections (wsconn.h); NULL when it could not be had */
    WebLoader wloader;
    int scale;
    int vw, vh;                      /* the viewport in CSS px */
    unsigned gen;
    BrPage *page;                    /* what is on screen */
    BrPage *next;                    /* the page being fetched; it replaces `page` when it has something to show */
    BrHist hist[BR_HIST_MAX];
    int nhist, hpos;
    char message[256];               /* a transient note for the status line */
    uint64_t message_until;
    bool dirty;                      /* the page's pixels are out of date */
    unsigned loads;                  /* pages that finished loading (successfully or as an error page), counted */
    uint64_t now_ms;
    char status[BR_MAX_URL + 64];
    char home[BR_MAX_URL];
    char cwd[BR_MAX_URL];
    /* scripts */
    bool scripting;                  /* HTML pages opened from now on run their scripts */
    int script_depth;                /* entries into a page's JavaScript on the C stack */
    uint64_t pump_started;           /* while brc_pump runs: when it started (core_mono_ms); the scripts it runs share one budget (review F11) */
    bool nav_deferred;               /* a navigation a script asked for, carried out by brc_pump */
    BrNav nav_how;
    char nav_url[BR_MAX_URL];
    int nav_delta;                   /* ... or history.go(delta) (nav_url empty) */
    unsigned nav_gen;                /* ... for the page of this generation: dropped if another is on screen by then */
    bool nav_by_script;              /* ... asked by a script (not by the person's click): the page it loads is marked by_page */
    bool loading_for_page;           /* (while brc_pump carries such a navigation out) */
    bool nav_post;                   /* ... a form's POST: its body and type */
    char *nav_body;
    size_t nav_body_len;
    char nav_type[100];
    char *console[BR_CONSOLE_LINES]; /* the last lines of the log */
    unsigned console_total;          /* lines logged so far */
    struct BrStore *stores;          /* web storage areas (storage.c): localStorage per origin, sessionStorage per origin */
    bool stores_dirty;               /* a localStorage changed since it was last written */
    uint64_t user_input_ms;          /* the last click or key of the person (monotonic): a script opens the file dialog only just after one */
    char cookie_file[BR_MAX_URL];    /* where the cookies that outlive the browser are kept ("": nowhere) */
    uint64_t cookies_saved;          /* brl_cookies_changes when the file was last written */
    uint64_t cookies_saved_ms;
} BrCore;

/* ---- web storage (storage.c) ---- */
#define BR_STORAGE_QUOTA (5u << 20)                               /* bytes of UTF-16 keys and values per origin */
#define BR_STORAGE_ORIGINS 10                                     /* ... and all the stores the browser holds together: ten origins' worth */
typedef struct BrStore BrStore;
size_t brst_quota(void);
BrStore *brst_get(BrCore *c, const char *origin, bool local);    /* local: localStorage (read from disk the first time); else sessionStorage */
size_t brst_length(const BrStore *s);
bool brst_key(const BrStore *s, size_t i, const uint16_t **k, size_t *kl);
bool brst_item(const BrStore *s, const uint16_t *k, size_t kl, const uint16_t **v, size_t *vl);
int  brst_set(BrCore *c, BrStore *s, const uint16_t *k, size_t kl, const uint16_t *v, size_t vl);   /* 0; -1 past the quota; -2 out of memory */
void brst_remove(BrCore *c, BrStore *s, const uint16_t *k, size_t kl);
void brst_clear(BrCore *c, BrStore *s);
void brst_flush(BrCore *c);                                       /* writes the localStorage areas that changed */
void brst_free_all(BrCore *c);

/* ---- life ---- */
BrCore *brc_new(const BrHost *host, int scale);               /* scale: device pixels per CSS pixel (the window's ui scale) */
void brc_free(BrCore *c);
int brc_wake_fd(const BrCore *c);                             /* poll this; when readable call brc_pump */
void brc_pump(BrCore *c, uint64_t now_ms);                    /* handle what the loader reports; also call it now and then (timers) */
bool brc_busy(const BrCore *c);                               /* a page or resource is still loading */
unsigned brc_loads(const BrCore *c);                          /* how many pages have finished so far (the window code traces it) */

/* ---- navigation: `text` is what a person typed (an address, a path) ---- */
void brc_go(BrCore *c, const char *text);
void brc_navigate(BrCore *c, const char *url, BrNav how);     /* an absolute URL */
void brc_navigate_post(BrCore *c, const char *url, const char *body, size_t len, const char *type);   /* a form that posts */
/* history.pushState / replaceState of the page on screen: the entry's URL (absolute, same origin: the caller checks) and state
 * (JSON or NULL); no load, no event. 0, or -1 when p is not the page on screen. */
int  brc_push_state(BrCore *c, BrPage *p, const char *url, const char *state, bool replace);
/* history.go(delta) (back: -1, forward: 1, 0: reload): carried out after the running script returns */
void brc_history_go(BrCore *c, int delta);
int  brc_history_length(const BrCore *c);
/* The file the person chose for an <input type=file> (BrHost.choose_file); dropped when the page is no longer that one. The page
 * gets input and change events; the file is read when the form is sent or a script reads input.files. */
void brc_file_chosen(BrCore *c, unsigned gen, WebNode *input, const char *path);
const struct BrChosen *core_chosen(const BrPage *p, const WebNode *input);   /* NULL: none chosen */
#define BR_MAX_UPLOAD (32u << 20)                                /* the largest file a form or a script sends */
uint8_t *core_read_upload(const char *path, size_t *len, char *why, size_t cap);   /* (forms.c) a chosen file, whole; NULL and why */
uint64_t core_mono_ms(void);                                                       /* a monotonic clock in ms */
const char *core_mime_of(const char *path);                                        /* a type for a file, by its name */
void brc_back(BrCore *c);
void brc_forward(BrCore *c);
void brc_reload(BrCore *c);
void brc_stop(BrCore *c);
bool brc_can_back(const BrCore *c);
bool brc_can_forward(const BrCore *c);
const char *brc_url(const BrCore *c);                         /* the address to show in the address bar */
const char *brc_title(const BrCore *c);                       /* the page title, or the address */
const char *brc_status(BrCore *c);                            /* the status line: the link under the pointer, progress, a note */
void brc_note(BrCore *c, const char *text);                   /* show a message in the status line for a few seconds */

/* ---- the view ---- */
void brc_set_viewport(BrCore *c, int w, int h);               /* CSS px */
bool brc_render(BrCore *c, BrSurface *dst, uint64_t now_ms);  /* paints the page into dst (0,0 is the viewport's corner); false when nothing was painted */
bool brc_take_dirty(BrCore *c);                               /* true once after anything changed on the page */
void brc_content_size(BrCore *c, int *w, int *h);             /* CSS px */
int brc_scroll_y(const BrCore *c);
void brc_scroll_to(BrCore *c, int y);
void brc_scroll_by(BrCore *c, int dy);

/* ---- input (viewport coordinates in CSS px) ---- */
int brc_pointer_move(BrCore *c, int x, int y, unsigned buttons);   /* returns a WebCursor */
void brc_pointer_down(BrCore *c, int x, int y, int button, int clicks);
void brc_pointer_up(BrCore *c, int x, int y, int button);
void brc_wheel(BrCore *c, int x, int y, int ticks);           /* ticks > 0: up */
bool brc_key(BrCore *c, uint8_t code, uint8_t mods, uint32_t ch);   /* true when the page took the key */
void brc_key_up(BrCore *c, uint8_t code, uint8_t mods);       /* a key was released (keyup for the page's scripts) */
void brc_focus_out(BrCore *c);                                /* the window lost the keyboard focus */

/* ---- scripts ---- */
void brc_set_scripting(BrCore *c, bool on);                   /* for the pages opened after the call; on unless $BROWSER_NOSCRIPT is set */
bool brc_scripting(const BrCore *c);
int brc_timer_wait(BrCore *c);                                /* milliseconds until the page has a timer due (-1: none): the window's tick */
unsigned brc_console_count(const BrCore *c);                  /* log lines so far */
const char *brc_console_line(const BrCore *c, unsigned i);    /* line i (0-based) while it is among the last BR_CONSOLE_LINES, else NULL */
char *brc_eval(BrCore *c, const char *code);                  /* tests: runs code in the page's realm, its result as text (free it) */

/* ---- what the lock icon says about the current page ---- */
typedef enum { BR_SEC_NONE, BR_SEC_PLAIN, BR_SEC_SECURE } BrSecurity;
BrSecurity brc_security(BrCore *c, char *text, size_t cap);    /* SECURE: https with a verified certificate; PLAIN: http; text is a sentence for a tooltip */

/* ---- selection, copying, find ---- */
void brc_select_all(BrCore *c);
bool brc_copy(BrCore *c);                                     /* copies the selection (or the selected text of a field) to the clipboard */
void brc_paste(BrCore *c, const char *text, size_t len);      /* text for the focused field */
bool brc_has_field_focus(const BrCore *c);
void brc_blur_field(BrCore *c);                               /* the keyboard went somewhere else (the address field): leave the page's field */
int brc_find(BrCore *c, const char *text, int direction);     /* 0 first/again, 1 next, -1 previous; returns the number of matches */
int brc_find_index(const BrCore *c);                          /* the current match, 1-based, 0 when none */
int brc_find_count(const BrCore *c);
void brc_find_done(BrCore *c);

/* ---- helpers shared by core.c, input.c, forms.c, script.c and domapi.c ---- */
void core_invalidate(BrCore *c);
void core_log(BrCore *c, int level, const char *text);                   /* a line of the browser's log */
void core_activate(BrCore *c, BrPage *p, WebNode *node);                 /* a click's default action on node (after the click event) */
void core_action(BrCore *c, BrPage *p, WebAction *a, bool events);       /* page_navigate_action; events false: no submit event (form.submit()) */
/* a navigation (a POST when body is not NULL) the page p asked for: carried out by brc_pump, dropped if p is no longer on screen then */
void core_navigate_later(BrCore *c, BrPage *p, const char *url, BrNav how, const char *body, size_t len, const char *type);
uint32_t core_fetch(BrCore *c, BrPage *p, const char *url, BrFetchKind fk);   /* a subresource of p through the loader (0: refused) */
uint32_t core_fetch_module(BrCore *c, BrPage *p, const char *url);           /* a module script: mode cors, credentials same-origin */
/* ... and one that cannot wait for the event loop (a script's import() of a module nobody fetched): waits for it here (at most
 * timeout_ms), returns its bytes (malloc'd, NULL on failure) with its result and its header fields (headers: malloc'd, NULL when
 * none were kept), and counts it as done */
uint8_t *core_fetch_now(BrCore *c, BrPage *p, uint32_t id, int timeout_ms, BrResult *r, size_t *len, char **headers);
void core_set_title(BrCore *c);
void page_scroll_clamp(BrCore *c, BrPage *p);
void page_apply_scroll(BrCore *c, BrPage *p);
bool page_control_geom(BrCore *c, BrPage *p, WebNode *node, WebDisplayItem *item, BrControlGeom *g);    /* geometry in viewport device pixels */
void page_navigate_action(BrCore *c, BrPage *p, WebAction *a);          /* does what web_doc_activate asked for; frees the action's strings */
bool field_is_text(WebNode *n);                                          /* a text input or textarea */
void field_focus(BrCore *c, BrPage *p, WebNode *node, bool at_click, int x_dev, int y_dev);
void field_blur(BrCore *c, BrPage *p);
bool field_key(BrCore *c, BrPage *p, uint8_t code, uint8_t mods, uint32_t ch);
void field_insert(BrCore *c, BrPage *p, const char *utf8, size_t len);
bool field_selection_text(BrPage *p, char **text, size_t *len);
void dropdown_open(BrCore *c, BrPage *p, WebNode *select);
void dropdown_close(BrCore *c, BrPage *p);
bool dropdown_pointer(BrCore *c, BrPage *p, int x, int y, int what);   /* what: 0 move, 1 down; true when the pointer is the dropdown's */
bool dropdown_key(BrCore *c, BrPage *p, uint8_t code);
void dropdown_draw(BrCore *c, BrPage *p, BrSurface *dst);
bool focus_next(BrCore *c, BrPage *p, int dir);
void scroll_into_view(BrCore *c, BrPage *p, WebNode *el);

/* generated pages (errpage.c): returns a malloc'd UTF-8 document */
typedef struct BrPageInfo {
    const char *kind;                /* "dns", "connect", "tls", "http", "file", ... see errpage.c */
    int status;                      /* HTTP status for kind "http" */
    const char *url;
    const char *detail;              /* the plain technical sentence */
    const char *extra;               /* a second line (the content type, a size...) or NULL */
} BrPageInfo;
char *br_error_page(const BrPageInfo *info, size_t *len);
char *br_blank_page(size_t *len);
char *br_about_page(size_t *len, int font_files, const char *font_dir);
char *br_home_page(size_t *len, const char *home);

#endif
