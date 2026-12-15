/*
 * The script host: one Kosuzu runtime per page (script.h), the WebScriptHost the engine calls, the budget that keeps a page's
 * scripts from taking the browser down, timers and animation frames, and the entry points through which the browser hands
 * the page its events. The DOM itself is domapi.c (natives) and dom_prelude.h (the JavaScript half).
 *
 * Follows the WHATWG HTML standard for what it implements: "scripting" (8.1: running classic scripts, reporting exceptions,
 * the microtask checkpoint after each callback), "timers" (8.6: setTimeout/setInterval with their ids, nesting clamps
 * simplified to a 4 ms floor for intervals), "animation frames" (8.10, run from a 16 ms timer), "the end" (13.2.7:
 * DOMContentLoaded at the document, load at the window), and the DOM standard's event dispatch (in the prelude).
 *
 * Every entry into JavaScript (brs_enter ... brs_leave) opens a scope for the values it makes, arms the deadline when it is the
 * outermost one, runs the microtasks before it returns, and asks for a new layout and paint: re-layout after a change is
 * nothing more than that, because the engine knows what is dirty and lays out again only then.
 */
#include "scriptint.h"
#include "urls.h"

#include <keys.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "dom_prelude.h"

uint64_t brs_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

bool brs_usable(const BrScript *s) { return s && s->ctx && s->doc && !s->disabled; }
bool brs_active(const BrScript *s) { return brs_usable(s); }
const WebScriptHost *brs_host(BrScript *s) { return s ? &s->host : NULL; }

/* ---------------------------------------------------------------- the log */

void brs_log(BrScript *s, int level, const char *text) { if (s && s->c) core_log(s->c, level, text); }

void brs_report(BrScript *s, JSValue error) {
    if (s->timed_out) return;                                         /* the interrupt: brs_leave says what happened */
    char *r = js_error_report(s->ctx, error);
    char line[600];
    if (r) {
        char *nl = strchr(r, '\n');                                  /* the message and the innermost frame: "TypeError: ... at f (x.js:3:5)" */
        if (nl) {
            char *at = nl + 1;
            while (*at == ' ') at++;
            char *end = strchr(at, '\n');
            if (end) *end = 0;
            *nl = 0;
            snprintf(line, sizeof line, "Uncaught %s (%s)", r, at);
        } else snprintf(line, sizeof line, "Uncaught %s", r);
        js_free_utf8(s->ctx, r);
    } else snprintf(line, sizeof line, "Uncaught exception");
    brs_log(s, 2, line);
}

void brs_relayout(BrScript *s) {
    if (!s->doc || !s->p) return;
    s->p->layout_dirty = true;
    core_invalidate(s->c);
}

/* ---------------------------------------------------------------- the budget */

static int interrupt_cb(JSRuntime *rt, void *opaque) {
    (void)rt;
    BrScript *s = opaque;
    if (s->deadline && brs_mono_ms() > s->deadline) { s->timed_out = true; return 1; }
    return 0;
}

static void clear_timers(BrScript *s) { s->ntimers = 0; }

static void disable(BrScript *s, const char *why) {
    if (s->disabled) return;
    s->disabled = true;
    clear_timers(s);
    brs_log(s, 2, why);
    if (s->c) brc_note(s->c, "A script on this page was stopped: scripts are off for this page");
}

int brs_enter(BrScript *s) {
    if (s->depth++ == 0) {
        uint64_t now = brs_mono_ms();
        s->deadline = now + s->budget_ms;
        s->timed_out = false;
        if (s->c->pump_started && s->c->pump_started + s->budget_ms < s->deadline) {   /* review F11: the entries of one turn of the window's
                                                                          * loop (brc_pump) share one budget */
            s->deadline = s->c->pump_started + s->budget_ms;
            if (now > s->deadline) s->timed_out = true;                 /* (spent already: stopped at once, whatever this entry does) */
        }
        js_runtime_set_stack_base(s->rt);                             /* the engine's C stack budget counts from here */
    }
    s->c->script_depth++;
    return js_scope_open(s->ctx);
}

static void deliver_mutations(BrScript *s);

void brs_leave(BrScript *s, int mark) {
    if (s->depth == 1 && !s->timed_out && s->nmuts) deliver_mutations(s);   /* the engine's records, now that its calls have returned */
    if (s->depth == 1 && !s->timed_out) {                             /* the microtask checkpoint, in slices so a flood of them meets the deadline */
        do js_run_jobs(s->rt, 500);                                   /* (also when none are queued: that is when rejections nobody handled are reported) */
        while (js_has_jobs(s->rt) && !s->timed_out && brs_mono_ms() <= s->deadline);
        if (js_has_jobs(s->rt) && brs_mono_ms() > s->deadline) s->timed_out = true;
    }
    js_scope_close(s->ctx, mark);
    s->c->script_depth--;
    if (--s->depth == 0) {
        s->deadline = 0;
        if (s->timed_out) {
            char why[200];
            snprintf(why, sizeof why, "A script ran for more than %u ms and was stopped; the page's scripts, timers and handlers are off from now on",
                     s->budget_ms);
            disable(s, why);
        }
        brs_relayout(s);
        brst_flush(s->c);                                             /* what the script put in localStorage is on disk before anything else happens */
        brs_modules_run(s);                                           /* module scripts a script inserted, whose graphs are here */
    }
}

/* ---------------------------------------------------------------- host hooks of the runtime */

static double hook_now(void *opaque) {
    (void)opaque;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)(ts.tv_nsec / 1000000);
}

static int hook_tz(void *opaque, double utc_ms) {
    (void)opaque;
    time_t t = (time_t)(utc_ms / 1000.0);
    struct tm tm;
    if (!localtime_r(&t, &tm)) return 0;
    return (int)(tm.tm_gmtoff / 60);
}

static void hook_error(JSContext *ctx, JSValue error, bool unhandled_rejection, void *opaque) {
    BrScript *s = opaque;
    (void)ctx;
    if (!s || s->timed_out) return;
    if (unhandled_rejection) {
        char *r = js_error_report(s->ctx, error);
        char line[600];
        snprintf(line, sizeof line, "Uncaught (in promise) %s", r ? r : "a rejected promise");
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (r) js_free_utf8(s->ctx, r);
        brs_log(s, 2, line);
    } else brs_report(s, error);
}

/* ---------------------------------------------------------------- the engine's callbacks */

static void name_of_script(BrScript *s, WebNode *script, char *out, size_t cap) {
    const char *src = web_element_get_attr(script, "src");
    char *abs = src ? web_doc_resolve_url(s->doc, src) : NULL;
    if (abs) { snprintf(out, cap, "%s", abs); web_free(s->doc, abs); return; }
    char base[BR_MAX_URL];
    const char *frag;
    br_url_split_fragment(web_doc_url(s->doc), base, sizeof base, &frag);
    snprintf(out, cap, "%s#script%d", base, ++s->inline_count);    /* an inline script: the page and its number */
}

static int host_run_script(void *user, WebDoc *doc, WebNode *script, const char *source, size_t len) {
    BrScript *s = user;
    if (!brs_usable(s) || doc != s->doc) return 0;
    const char *type = web_element_get_attr(script, "type");
    if (type && !strcasecmp(type, "module")) {                         /* (modules.c: it runs when its graph is here) */
        brs_module_script(s, script, source, len, web_element_get_attr(script, "src") == NULL);
        return 0;
    }
    char name[512];
    name_of_script(s, script, name, sizeof name);
    WebNode *outer = s->current_script;
    s->current_script = script;
    int mark = brs_enter(s);
    JSValue r = js_eval(s->ctx, source, len, name, JS_EVAL_SCRIPT);
    if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
    brs_leave(s, mark);
    s->current_script = outer;
    return 0;
}

static void host_lifecycle(void *user, WebDoc *doc, int event) {
    BrScript *s = user;
    if (!brs_usable(s) || doc != s->doc) return;
    if (brs_modules_hold(s, event)) return;                            /* module scripts first (modules.c fires it then) */
    brs_fire_lifecycle(s, event);
}

void brs_fire_lifecycle(BrScript *s, int event) {
    if (!brs_usable(s)) return;
    int mark = brs_enter(s);
    JSValue f = js_get_str(s->ctx, s->api, "lifecycle");
    JSValue a = js_int(event);
    JSValue r = f == JS_EXCEPTION ? JS_EXCEPTION : js_call(s->ctx, f, JS_UNDEFINED, 1, &a);
    if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
    brs_leave(s, mark);
}

static void host_mutation(void *user, WebDoc *doc, const WebMutation *m);

static void drop_runtime(BrScript *s) {
    if (s->rt) js_runtime_free(s->rt);                                /* every wrapper, listener and timer callback with it */
    s->rt = NULL;
    s->ctx = NULL;
}

static void host_document_freed(void *user, WebDoc *doc) {
    BrScript *s = user;
    if (!s || doc != s->doc) return;
    s->doc = NULL;
    drop_runtime(s);
}

/* ---------------------------------------------------------------- life */

BrScript *brs_new(BrCore *c, BrPage *p) {
    BrScript *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->c = c;
    s->p = p;
    const char *b = getenv("BROWSER_SCRIPT_MS");                       /* a knob for the tests: a shorter budget */
    s->budget_ms = b && atoi(b) > 0 ? (unsigned)atoi(b) : BR_SCRIPT_BUDGET_MS;
    const char *m = getenv("BROWSER_SCRIPT_MEMORY");
    JSRuntimeOptions o;
    memset(&o, 0, sizeof o);
    o.memory_limit = m && atol(m) > 0 ? (size_t)atol(m) : BR_SCRIPT_MEMORY;
    s->rt = js_runtime_new(&o);
    if (!s->rt) { free(s); return NULL; }
    JSHostHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.now_ms = hook_now;
    hooks.tz_offset_min = hook_tz;
    hooks.report_error = hook_error;
    hooks.load_module = brs_module_hook;                               /* (modules.c) */
    hooks.import_meta = brs_import_meta_hook;
    hooks.opaque = s;
    js_runtime_set_host_hooks(s->rt, &hooks);
    js_runtime_set_interrupt_handler(s->rt, interrupt_cb, s);
    s->ctx = js_context_new(s->rt);
    s->node_class = s->ctx ? brs_register_class(s) : -1;
    if (!s->ctx || s->node_class < 0) { drop_runtime(s); free(s); return NULL; }
    js_context_set_opaque(s->ctx, s);
    s->t0 = brs_mono_ms();
    for (int i = 0; i < BRS_P_COUNT; i++) s->protos[i] = JS_UNDEFINED;
    s->api = JS_UNDEFINED;
    s->host.user = s;
    s->host.run_script = host_run_script;
    s->host.mutation = host_mutation;                                  /* for MutationObservers (re-layout needs nothing: the engine marks what is dirty) */
    s->host.lifecycle = host_lifecycle;
    s->host.document_freed = host_document_freed;
    return s;
}

/* The prelude runs once the document exists (the binding's `document`). */
void brs_attach(BrScript *s, WebDoc *doc) {
    if (!s || !s->ctx) return;
    s->doc = doc;
    br_origin(web_doc_url(doc), s->origin, sizeof s->origin);
    s->depth = 1;                                                      /* the prelude is not a page's script: no budget, no relayout */
    s->c->script_depth++;
    js_runtime_set_stack_base(s->rt);
    int mark = js_scope_open(s->ctx);
    bool ok = false;
    JSValue fn = js_eval(s->ctx, br_dom_prelude, strlen(br_dom_prelude), "<kyouko-dom>", JS_EVAL_SCRIPT);
    if (fn != JS_EXCEPTION) {
        JSValue nat = brs_natives(s);
        JSValue api = nat == JS_EXCEPTION ? JS_EXCEPTION : js_call(s->ctx, fn, JS_UNDEFINED, 1, &nat);
        ok = api != JS_EXCEPTION && js_is_object(api) && js_is_object(s->protos[BRS_P_COUNT - 1]);    /* setProtos ran */
        if (ok) { s->api = api; js_pin(s->ctx, api); }
    }
    if (!ok) {
        JSValue e = js_take_exception(s->ctx);
        char *r = js_error_report(s->ctx, e);
        char line[600];
        snprintf(line, sizeof line, "The page's scripts cannot run: the DOM binding failed to start (%s)", r ? r : "?");
        if (r) js_free_utf8(s->ctx, r);
        s->disabled = true;
        brs_log(s, 2, line);
    }
    js_scope_close(s->ctx, mark);
    s->depth = 0;
    s->c->script_depth--;
}

void brs_free(BrScript *s) {
    if (!s) return;
    brs_ws_free_all(s);                                               /* its WebSockets close with 1001 (Going Away) on their threads */
    drop_runtime(s);
    brs_net_free_all(s);                                              /* (the loader cancels their requests with the page's generation) */
    brs_modules_free(s);
    for (int i = 0; i < s->nmuts; i++) { free(s->muts[i].attr); free(s->muts[i].old); }
    free(s->muts);
    free(s->timers);
    free(s->fetches);
    free(s);
}

/* ---------------------------------------------------------------- scripts that scripts insert (HTML 4.12.1.1 "prepare the script element",
 * for the elements the prelude saw made with createElement: inline ones run when they are inserted, external ones as async scripts) */

void brs_run_text(BrScript *s, WebNode *el, const char *text, size_t len, const char *name) {
    WebNode *outer = s->current_script;
    s->current_script = el;
    JSValue r = js_eval(s->ctx, text, len, name, JS_EVAL_SCRIPT);
    if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
    s->current_script = outer;
}

int brs_add_fetch(BrScript *s, WebNode *el, const char *url) {
    if (s->nfetches == s->cap_fetches) {
        int nc = s->cap_fetches ? s->cap_fetches * 2 : 8;
        struct BrsFetch *nf = realloc(s->fetches, (size_t)nc * sizeof *nf);
        if (!nf) return 0;
        s->fetches = nf;
        s->cap_fetches = nc;
    }
    uint32_t id = core_fetch(s->c, s->p, url, BR_F_SCRIPT);
    if (!id) return 0;
    s->fetches[s->nfetches].id = id;
    s->fetches[s->nfetches].el = el;
    s->nfetches++;
    return 1;
}

bool brs_fetch_done(BrScript *s, uint32_t id, int status, const void *data, size_t len) {
    if (s->nmods && brs_module_fetch_done(s, id, status, data, len)) return true;
    int i = 0;
    while (i < s->nfetches && s->fetches[i].id != id) i++;
    if (i == s->nfetches) return false;
    WebNode *el = s->fetches[i].el;
    s->fetches[i] = s->fetches[--s->nfetches];
    if (!brs_usable(s)) return true;
    if (status < 0 || !data) { brs_event(s, el, "error", false, false); return true; }
    char name[512];
    name_of_script(s, el, name, sizeof name);
    int mark = brs_enter(s);
    brs_run_text(s, el, data, len, name);
    brs_leave(s, mark);
    brs_event(s, el, "load", false, false);
    return true;
}

/* ---------------------------------------------------------------- timers */

int brs_timer_add(BrScript *s, double delay, bool repeat) {
    if (!brs_usable(s) || s->ntimers >= BR_SCRIPT_TIMERS) return 0;
    if (s->ntimers == s->cap_timers) {
        int nc = s->cap_timers ? s->cap_timers * 2 : 32;
        BrsTimer *nt = realloc(s->timers, (size_t)nc * sizeof *nt);
        if (!nt) return 0;
        s->timers = nt;
        s->cap_timers = nc;
    }
    if (!(delay >= 0)) delay = 0;                                       /* NaN and negatives: now */
    if (delay > 2147483647.0) delay = 2147483647.0;
    uint32_t d = (uint32_t)delay;
    if (repeat && d < 4) d = 4;                                          /* an interval of 0 would keep the window busy */
    if (++s->next_timer == 0) s->next_timer = 1;
    BrsTimer *t = &s->timers[s->ntimers++];
    t->id = s->next_timer;
    t->interval = d;
    t->repeat = repeat;
    t->due = brs_mono_ms() + d;
    if (s->c) core_invalidate(s->c);                                    /* the window recomputes when to wake */
    return (int)t->id;
}

void brs_timer_clear(BrScript *s, uint32_t id) {
    for (int i = 0; i < s->ntimers; i++)
        if (s->timers[i].id == id) {
            memmove(&s->timers[i], &s->timers[i + 1], (size_t)(s->ntimers - i - 1) * sizeof s->timers[0]);
            s->ntimers--;
            return;
        }
}

int brs_timer_wait(const BrScript *s, uint64_t now_unused) {
    (void)now_unused;
    if (!brs_usable(s) || !s->ntimers) return -1;
    uint64_t now = brs_mono_ms(), first = UINT64_MAX;
    for (int i = 0; i < s->ntimers; i++) if (s->timers[i].due < first) first = s->timers[i].due;
    return first <= now ? 0 : (int)(first - now > 600000 ? 600000 : first - now);
}

static int cmp_due(const void *a, const void *b) {
    const BrsTimer *x = a, *y = b;
    if (x->due != y->due) return x->due < y->due ? -1 : 1;
    return x->id < y->id ? -1 : x->id > y->id;
}

int brs_run_timers(BrScript *s, uint64_t now_unused) {
    if (!brs_usable(s) || !s->ntimers) return brs_timer_wait(s, now_unused);
    uint64_t now = brs_mono_ms();
    BrsTimer due[128];                                                   /* the ones due now, in the order they became due; later ones next time */
    int n = 0;
    for (int i = 0; i < s->ntimers && n < 128; i++) if (s->timers[i].due <= now) due[n++] = s->timers[i];
    qsort(due, (size_t)n, sizeof due[0], cmp_due);
    for (int k = 0; k < n && brs_usable(s); k++) {
        BrsTimer *t = NULL;
        for (int i = 0; i < s->ntimers; i++) if (s->timers[i].id == due[k].id) t = &s->timers[i];
        if (!t) continue;                                                /* cleared by an earlier callback */
        uint32_t id = t->id;
        if (t->repeat) t->due = brs_mono_ms() + t->interval;
        else brs_timer_clear(s, id);
        int mark = brs_enter(s);
        JSValue f = js_get_str(s->ctx, s->api, "timer");
        JSValue a = js_number((double)id);
        JSValue r = f == JS_EXCEPTION ? JS_EXCEPTION : js_call(s->ctx, f, JS_UNDEFINED, 1, &a);
        if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
        brs_leave(s, mark);
    }
    return brs_timer_wait(s, now_unused);
}

/* ---------------------------------------------------------------- events from the browser */

/* calls api[name](args...) in an entry of its own; true unless it returned false (preventDefault) */
static bool api_call(BrScript *s, const char *name, int argc, JSValue *argv, int mark) {
    for (int i = 0; i < argc; i++)
        if (argv[i] == JS_EXCEPTION) {                                     /* a wrapper or a string could not be made (out of memory) */
            brs_report(s, js_take_exception(s->ctx));
            brs_leave(s, mark);
            return true;
        }
    JSValue f = js_get_str(s->ctx, s->api, name);
    JSValue r = f == JS_EXCEPTION ? JS_EXCEPTION : js_call(s->ctx, f, JS_UNDEFINED, argc, argv);
    bool go = true;
    if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
    else if (r == JS_FALSE) go = false;
    brs_leave(s, mark);
    return go;
}

/* Hatate's mutation records (WebScriptHost.mutation) for the page's MutationObservers (DOM 4.3, "queue a mutation record"). The engine
 * reports a change while it is making it (inside web_node_insert_before's loop over a fragment, say), so no JavaScript may run here: a
 * page's code would run in the middle of the engine's tree operation (review F2: the prelude's moQueue calls built-ins a page can
 * replace). The records are kept in C and handed to the prelude after the engine's call has returned: at the end of the script that
 * caused them, before its microtasks (brs_leave), or at the next brc_pump for changes the core made (a <details> toggled). The
 * observers get them in a microtask, as the DOM standard says; takeRecords() in the same script sees them only after it. */
#define BRS_MAX_MUTATIONS 200000

static void host_mutation(void *user, WebDoc *doc, const WebMutation *m) {
    BrScript *s = user;
    if (!s->observers || !brs_usable(s) || doc != s->doc) return;
    if (s->nmuts >= BRS_MAX_MUTATIONS) { s->muts_dropped = true; return; }
    if (s->nmuts == s->cap_muts) {
        int nc = s->cap_muts ? s->cap_muts * 2 : 64;
        BrsMutation *nm = realloc(s->muts, (size_t)nc * sizeof *nm);
        if (!nm) { s->muts_dropped = true; return; }
        s->muts = nm;
        s->cap_muts = nc;
    }
    BrsMutation *r = &s->muts[s->nmuts++];
    r->kind = (int)m->kind;
    r->target = m->target;
    r->added = m->added;
    r->removed = m->removed;
    r->prev = m->prev_sibling;
    r->next = m->next_sibling;
    r->attr = m->attr_name ? strdup(m->attr_name) : NULL;
    r->old = m->old_value ? strdup(m->old_value) : NULL;
}

/* hands the kept records to the prelude; inside an entry (depth > 0) */
static void deliver_mutations(BrScript *s) {
    for (int round = 0; s->nmuts && round < 16; round++) {               /* (what the page's code does while it gets them: again) */
        BrsMutation *list = s->muts;
        int n = s->nmuts;
        s->muts = NULL;
        s->nmuts = s->cap_muts = 0;
        for (int i = 0; i < n; i++) {
            BrsMutation *r = &list[i];
            if (brs_usable(s) && !s->timed_out) {
                JSValue a[8] = { js_int(r->kind), brs_wrap(s, r->target), brs_wrap(s, r->added), brs_wrap(s, r->removed), brs_wrap(s, r->prev),
                                 brs_wrap(s, r->next), r->attr ? js_string(s->ctx, r->attr, (size_t)-1) : JS_NULL, r->old ? js_string(s->ctx, r->old, (size_t)-1) : JS_NULL };
                bool ok = true;
                for (int k = 0; k < 8; k++) if (a[k] == JS_EXCEPTION) ok = false;
                JSValue f = ok ? js_get_str(s->ctx, s->api, "mutation") : JS_EXCEPTION;
                if (f == JS_EXCEPTION || js_call(s->ctx, f, JS_UNDEFINED, 8, a) == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
            }
            free(r->attr);
            free(r->old);
        }
        free(list);
    }
    if (s->muts_dropped) { s->muts_dropped = false; brs_log(s, 1, "More mutation records than the browser keeps came at once: some were not reported"); }
}

void brs_flush_mutations(BrScript *s) {
    if (!s || !s->nmuts) return;
    if (!brs_usable(s)) { for (int i = 0; i < s->nmuts; i++) { free(s->muts[i].attr); free(s->muts[i].old); } s->nmuts = 0; return; }
    int mark = brs_enter(s);
    deliver_mutations(s);
    brs_leave(s, mark);
}

bool brs_mouse(BrScript *s, WebNode *target, const char *type, int x, int y, int button, int detail, uint8_t mods) {
    if (!brs_usable(s) || !target) return true;
    int mark = brs_enter(s);
    JSValue a[7] = { brs_wrap(s, target), js_string(s->ctx, type, (size_t)-1), js_int(x), js_int(y), js_int(button), js_int(detail), js_int(mods) };
    return api_call(s, "mouse", 7, a, mark);
}

bool brs_event(BrScript *s, WebNode *target, const char *type, bool bubbles, bool cancelable) {
    if (!brs_usable(s) || !target) return true;
    int mark = brs_enter(s);
    JSValue a[4] = { brs_wrap(s, target), js_string(s->ctx, type, (size_t)-1), js_bool(bubbles), js_bool(cancelable) };
    return api_call(s, "event", 4, a, mark);
}

/* the KeyboardEvent's key, code and legacy keyCode for a key of shared/keys.h and the character it typed */
static void key_names(uint8_t code, uint8_t mods, uint32_t ch, char *key, size_t kcap, char *cname, size_t ccap, int *kc) {
    static const struct { uint8_t code; const char *key, *name; int kc; } named[] = {
        { KEY_ENTER, "Enter", "Enter", 13 }, { KEY_KPENTER, "Enter", "NumpadEnter", 13 }, { KEY_TAB, "Tab", "Tab", 9 },
        { KEY_BACKSPACE, "Backspace", "Backspace", 8 }, { KEY_ESC, "Escape", "Escape", 27 }, { KEY_DELETE, "Delete", "Delete", 46 },
        { KEY_UP, "ArrowUp", "ArrowUp", 38 }, { KEY_DOWN, "ArrowDown", "ArrowDown", 40 }, { KEY_LEFT, "ArrowLeft", "ArrowLeft", 37 },
        { KEY_RIGHT, "ArrowRight", "ArrowRight", 39 }, { KEY_HOME, "Home", "Home", 36 }, { KEY_END, "End", "End", 35 },
        { KEY_PAGEUP, "PageUp", "PageUp", 33 }, { KEY_PAGEDOWN, "PageDown", "PageDown", 34 }, { KEY_INSERT, "Insert", "Insert", 45 },
        { KEY_SPACE, " ", "Space", 32 }, { KEY_LSHIFT, "Shift", "ShiftLeft", 16 }, { KEY_RSHIFT, "Shift", "ShiftRight", 16 },
        { KEY_LCTRL, "Control", "ControlLeft", 17 }, { KEY_RCTRL, "Control", "ControlRight", 17 }, { KEY_LALT, "Alt", "AltLeft", 18 },
        { KEY_RALT, "Alt", "AltRight", 18 }, { KEY_CAPSLOCK, "CapsLock", "CapsLock", 20 }, { KEY_F1, "F1", "F1", 112 }, { KEY_F2, "F2", "F2", 113 },
        { KEY_F3, "F3", "F3", 114 }, { KEY_F4, "F4", "F4", 115 }, { KEY_F5, "F5", "F5", 116 }, { KEY_F6, "F6", "F6", 117 }, { KEY_F7, "F7", "F7", 118 },
        { KEY_F8, "F8", "F8", 119 }, { KEY_F9, "F9", "F9", 120 }, { KEY_F10, "F10", "F10", 121 }, { KEY_F11, "F11", "F11", 122 }, { KEY_F12, "F12", "F12", 123 },
    };
    static const char row1[] = "qwertyuiop", row2[] = "asdfghjkl", row3[] = "zxcvbnm";
    snprintf(key, kcap, "Unidentified");
    cname[0] = 0;
    *kc = 0;
    char letter = 0;
    if (code >= KEY_Q && code <= KEY_P) letter = row1[code - KEY_Q];
    else if (code >= KEY_A && code <= KEY_L) letter = row2[code - KEY_A];
    else if (code >= KEY_Z && code <= KEY_M) letter = row3[code - KEY_Z];
    if (letter) { snprintf(cname, ccap, "Key%c", letter - 32); *kc = letter - 32; }
    else if (code >= KEY_1 && code <= KEY_0) { char dg = code == KEY_0 ? '0' : (char)('1' + code - KEY_1); snprintf(cname, ccap, "Digit%c", dg); *kc = dg; }
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++)
        if (named[i].code == code && code) { snprintf(key, kcap, "%s", named[i].key); snprintf(cname, ccap, "%s", named[i].name); *kc = named[i].kc; return; }
    if (ch >= 32 && ch != 127) {                                         /* the character typed, as UTF-8 */
        char enc[5] = { 0 };
        if (ch < 0x80) enc[0] = (char)ch;
        else if (ch < 0x800) { enc[0] = (char)(0xC0 | ch >> 6); enc[1] = (char)(0x80 | (ch & 0x3F)); }
        else if (ch < 0x10000) { enc[0] = (char)(0xE0 | ch >> 12); enc[1] = (char)(0x80 | ((ch >> 6) & 0x3F)); enc[2] = (char)(0x80 | (ch & 0x3F)); }
        else { enc[0] = (char)(0xF0 | ch >> 18); enc[1] = (char)(0x80 | ((ch >> 12) & 0x3F)); enc[2] = (char)(0x80 | ((ch >> 6) & 0x3F)); enc[3] = (char)(0x80 | (ch & 0x3F)); }
        snprintf(key, kcap, "%s", enc);
        if (!*kc) *kc = ch >= 'a' && ch <= 'z' ? (int)ch - 32 : ch < 128 ? (int)ch : 0;
    } else if (letter) snprintf(key, kcap, "%c", (mods & MOD_SHIFT) ? letter - 32 : letter);
}

bool brs_key(BrScript *s, WebNode *target, const char *type, uint8_t code, uint8_t mods, uint32_t ch) {
    if (!brs_usable(s) || !target) return true;
    char key[16], cname[24];
    int kc;
    key_names(code, mods, ch, key, sizeof key, cname, sizeof cname, &kc);
    int mark = brs_enter(s);
    JSValue a[6] = { brs_wrap(s, target), js_string(s->ctx, type, (size_t)-1), js_string(s->ctx, key, (size_t)-1),
                     js_string(s->ctx, cname, (size_t)-1), js_int(kc), js_int(mods) };
    return api_call(s, "key", 6, a, mark);
}

void brs_run_url(BrScript *s, const char *url) {
    if (!brs_usable(s)) return;
    const char *code = strchr(url, ':');
    if (!code) return;
    char *text = strdup(code + 1);
    if (!text) return;
    size_t n = br_percent_decode(text);                                  /* javascript:alert(%22hi%22) */
    int mark = brs_enter(s);
    JSValue r = js_eval(s->ctx, text, n, web_doc_url(s->doc), JS_EVAL_SCRIPT);
    if (r == JS_EXCEPTION) brs_report(s, js_take_exception(s->ctx));
    brs_leave(s, mark);
    free(text);
}

/* HTML 7.4.6.4 "update document for history step application": popstate with the entry's state (deserialised: JSON here), then
 * hashchange (7.4.2.3.3) */
void brs_popstate(BrScript *s, const char *state_json) {
    if (!brs_usable(s)) return;
    int mark = brs_enter(s);
    JSValue a = state_json ? js_string(s->ctx, state_json, (size_t)-1) : JS_NULL;
    api_call(s, "popstate", 1, &a, mark);
}

void brs_hashchange(BrScript *s, const char *old_url, const char *new_url) {
    if (!brs_usable(s)) return;
    int mark = brs_enter(s);
    JSValue a[2] = { js_string(s->ctx, old_url, (size_t)-1), js_string(s->ctx, new_url, (size_t)-1) };
    api_call(s, "hashchange", 2, a, mark);
}

char *brs_eval(BrScript *s, const char *code) {
    if (!brs_usable(s)) return strdup(s && s->disabled ? "(scripts are off for this page)" : "(no scripts on this page)");
    int mark = brs_enter(s);
    JSValue r = js_eval(s->ctx, code, strlen(code), "<browsertool>", JS_EVAL_SCRIPT);
    char *out = NULL;
    if (r == JS_EXCEPTION) {
        JSValue e = js_take_exception(s->ctx);
        char *rep = s->timed_out ? NULL : js_error_report(s->ctx, e);
        size_t l = rep ? strlen(rep) + 10 : 32;
        out = malloc(l);
        if (out) snprintf(out, l, "Uncaught %s", rep ? rep : "(interrupted)");
        if (rep) js_free_utf8(s->ctx, rep);
    } else {
        char *t = js_to_utf8(s->ctx, r, NULL);
        if (!t) js_take_exception(s->ctx);
        out = strdup(t ? t : "(unprintable)");
        if (t) js_free_utf8(s->ctx, t);
    }
    brs_leave(s, mark);
    return out;
}
